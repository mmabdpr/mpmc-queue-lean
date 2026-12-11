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
 * Unit tests for the static shared-memory implementation helpers.  The
 * implementation translation unit is compiled into this test so the helpers
 * can be exercised directly without widening the production ABI.  The libc
 * interposers fault-inject the same cold-path failures production reports, so
 * the tests stay deterministic on a healthy filesystem.  This file is never
 * part of a shipped artifact.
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

#include "test_shm_util.h"
#include "test_util.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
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
// NOLINTNEXTLINE(misc-include-cleaner): provides flock and LOCK_* directly; the macOS SDK header model does not record it
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
// NOLINTNEXTLINE(misc-include-cleaner): provides ssize_t/off_t/mode_t/uid_t directly; the macOS SDK header model does not record it
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/sysctl.h>
#else
#include <sys/statfs.h>
#include <sys/vfs.h>
#endif

/* Byte-wise copies and fills.  A target whose C library declares memcpy and
 * memset as functions makes the analyzer report them as unsafe buffer
 * handling and reports the byte literals they carry, while a target that
 * lowers them to builtins reports nothing; the harness spells the copies out
 * so its own code is portable and production sources keep their line-local
 * exceptions. */
static void zero_bytes(void *destination, size_t count) {
  uint8_t *destination_bytes = destination;
  for (size_t index = 0U; index < count; ++index) {
    destination_bytes[index] = 0U;
  }
}

/* The pattern leads and the extent trails so the two integer parameters are
 * not adjacent and cannot be swapped by mistake. */
static void fill_bytes(int value, void *destination, size_t count) {
  uint8_t *destination_bytes = destination;
  for (size_t index = 0U; index < count; ++index) {
    destination_bytes[index] = (uint8_t)value;
  }
}

/* The extent sits between the two pointer parameters so the analyzer does not
 * see two adjacent parameters of similar type that a caller could swap. */
static void copy_bytes(void *destination, size_t count, const void *source) {
  uint8_t *destination_bytes = destination;
  const uint8_t *source_bytes = source;
  for (size_t index = 0U; index < count; ++index) {
    destination_bytes[index] = source_bytes[index];
  }
}

/*
 * This translation unit is a fault-injection harness: literal fault values and
 * long linear test tables are intentional.
 */

/* Forward declarations of the interposed libc entry points.  The headers are
 * all included above so the implementation translation unit can be included
 * with the interposition macros active without redeclaring libc symbols. */
int test_open(const char *path, int flags, ...);
int test_openat(int dir_fd, const char *path, int flags, ...);
int test_close(int descriptor);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
ssize_t test_read(int descriptor, void *buf, size_t count);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to off_t
ssize_t test_pread(int descriptor, void *buf, size_t count, off_t offset);
ssize_t test_pwrite(int descriptor, const void *buf, size_t count,
                    off_t offset);
int test_fstat(int descriptor, struct stat *metadata);
int test_fstatat(int dir_fd, const char *path, struct stat *metadata,
                 int flags);
int test_stat(const char *path, struct stat *metadata);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to mode_t
int test_mkdir(const char *path, mode_t mode);
int test_ftruncate(int descriptor, off_t length);
int test_fsync(int descriptor);
int test_flock(int descriptor, int operation);
void *test_mmap(void *address, size_t length, int protection, int flags,
                int descriptor, off_t offset);
void *test_malloc(size_t size);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to uid_t
int test_getpwuid_r(uid_t uid, struct passwd *entry, char *buf, size_t buflen,
                    struct passwd **result);
long test_sysconf(int name);
int test_fstatfs(int descriptor, struct statfs *status);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK and glibc header models do not map <time.h> to clockid_t
int test_clock_gettime(clockid_t clock_id, struct timespec *value);
int test_shm_open(const char *name, int flags, mode_t mode);
int test_fcntl(int descriptor, int command, ...);
int test_vsnprintf(char *buf, size_t cap, const char *format, va_list args);
void *test_calloc(size_t count, size_t size);
int test_shm_unlink(const char *name);
int test_pthread_atfork(void (*prepare)(void), void (*parent)(void),
                        void (*child)(void));
#if defined(__APPLE__)
int test_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp,
                      size_t newlen);
#endif

#define open test_open
#define openat test_openat
#define close test_close
#define read test_read
#define pread test_pread
#define pwrite test_pwrite
#define fstat test_fstat
#define fstatat test_fstatat
#define stat(...) test_stat(__VA_ARGS__)
#define mkdir test_mkdir
#define ftruncate test_ftruncate
#define fsync test_fsync
#define flock test_flock
#define mmap test_mmap
#define malloc test_malloc
#define getpwuid_r test_getpwuid_r
#define sysconf test_sysconf
#define fstatfs test_fstatfs
#define clock_gettime test_clock_gettime
#define shm_open test_shm_open
#define fcntl test_fcntl
#define calloc test_calloc
#define shm_unlink test_shm_unlink
#define pthread_atfork test_pthread_atfork
/* macOS <stdio.h> defines vsnprintf as a fortified macro; replace it so the
 * implementation translation unit reaches the fault-injecting wrapper.  Branch
 * attribution at the call site survives only because the implementation calls
 * it parenthesised as (vsnprintf): a fortifiable call would gain a folded
 * branch region in the builds that use the real macro, so keep that spelling
 * rather than "simplifying" it. */
#undef vsnprintf
#define vsnprintf test_vsnprintf
#if defined(__APPLE__)
#define sysctlbyname test_sysctlbyname
#endif

static int test_cell_lock_free(void);
#define MPMC_TEST_CELL_LOCK_FREE test_cell_lock_free

/* The harness uses the queue types and ABI constants directly, so include the
 * implementation header here, under the same test seam the textual include
 * below uses, and make its defining header visible to include-cleaner. */
#define MPMC_SHM_ATOMICS 1
#include "mpmc/detail/impl.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
// NOLINTNEXTLINE(bugprone-suspicious-include): unit-test build of the implementation translation unit to reach its static helpers without widening the production ABI
#include "../src/mpmc_shm.c"
#pragma GCC diagnostic pop

#undef open
#undef openat
#undef close
#undef read
#undef pread
#undef pwrite
#undef fstat
#undef fstatat
#undef stat
#undef mkdir
#undef ftruncate
#undef fsync
#undef flock
#undef mmap
#undef malloc
#undef getpwuid_r
#undef sysconf
#undef fstatfs
#undef clock_gettime
#undef shm_open
#undef fcntl
#undef calloc
#undef shm_unlink
#undef pthread_atfork
#undef vsnprintf
#if defined(__APPLE__)
#undef sysctlbyname
#endif

/* Fault injection state.  A positive counter makes the next matching calls
 * fail (or return a canned value); zero leaves the real libc call in place. */
enum fault_index {
  FAULT_OPEN,
  FAULT_OPENAT,
  FAULT_READ,
  FAULT_PREAD,
  FAULT_PWRITE,
  FAULT_FSTAT,
  FAULT_FSTATAT,
  FAULT_STAT,
  FAULT_MKDIR,
  FAULT_FTRUNCATE,
  FAULT_FSYNC,
  FAULT_FLOCK,
  FAULT_MMAP,
  FAULT_MALLOC,
  FAULT_GETPWUID,
  FAULT_SYSCONF,
  FAULT_FSTATFS,
  FAULT_CLOCK,
  FAULT_SHM_OPEN,
  FAULT_FCNTL,
  FAULT_FORMAT,
  FAULT_CALLOC,
  FAULT_SHM_UNLINK,
  FAULT_COUNT
};

enum { FAULT_QUEUE_SLOTS = 8 };

/* Named fixture literals: permissions, extents, and clock arithmetic shared by
 * several tests, so the values carry their meaning at every call site. */
enum test_fixture_literal {
  TEST_MODE_FILE_PRIVATE = 0600,
  TEST_MODE_FILE_SHARED = 0644,
  TEST_MODE_FILE_READ_ONLY = 0400,
  TEST_MODE_DIR_PRIVATE = 0700,
  TEST_MODE_DIR_SHARED = 0755,
  TEST_CLOCK_MS_PER_SECOND = 1000,
  TEST_NS_PER_MS = 1000000,
  TEST_SLEEP_MS = 1001,
  TEST_LOCK_TIMEOUT_MS = 1000,
  TEST_RANDOM_BYTES = 16,
  TEST_IO_BYTES = 8,
  TEST_SLOT_SIZE = 64,
  TEST_BUFFER_BYTES = 64,
  TEST_SMALL_BUFFER_BYTES = 8,
  TEST_WITNESS_EPOCH = 7,
  TEST_CLOCK_STEP_MS = 3000,
  TEST_CLOCK_TICKS = 8,
  TEST_FSTAT_SKIP_LIVE = 5,
  TEST_FSTAT_SKIP_SHM = 6,
  TEST_LONG_ROOT_BYTES = 4096,
  TEST_LONG_ROOT_END = 4092,
  TEST_MARKER_BYTE = 123,
  TEST_INVALID_PEERS = 99,
  /* Distinct byte patterns keep nonce and checksum fixtures apart. */
  TEST_PATTERN_A = 0x11,
  TEST_PATTERN_B = 0x22,
  TEST_PATTERN_C = 0x33,
  TEST_PATTERN_D = 0x44,
  TEST_PATTERN_E = 0x55,
  TEST_SHM_SHORT_BYTES = 128,
  TEST_SHM_HEADER_ONLY_BYTES = 1024,
  TEST_DECIMAL_BASE = 10,
  TEST_DIGITS_MAX = 32
};

/* The fault injectors and the tests share one mutable state object; keeping it
 * a single file-scope value avoids a scatter of loose globals. */
static struct fault_state {
  int remaining[FAULT_COUNT];
  int error[FAULT_COUNT];
  int skip[FAULT_COUNT];
  int value[FAULT_COUNT];
  int read_zero_remaining;
  int pread_remaining;
  const uint8_t *pread_bytes;
  size_t pread_size;
  struct stat stat;
  int stat_remaining;
  struct stat stat_sequence[2];
  int stat_sequence_remaining;
  struct stat fstatat;
  int fstatat_remaining;
  struct stat path_stat;
  int path_stat_remaining;
  struct statfs statfs;
  int statfs_remaining;
  int statfs_skip;
  struct passwd password;
  int password_remaining;
  int password_empty;
  int password_result_null;
  int password_dir_null;
  int sysconf_value;
  int sysconf_remaining;
  int sysctl_zero_length_remaining;
  long clock_ms;
  int clock_remaining;
  int clock_step;
  int fcntl_fail_command;
  int format_skip;
  int format_result;
  int cell_lock_free_value;
} faults; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): interposers and tests share this fault state

static int take_fault(int index) {
  if (faults.remaining[index] <= 0) {
    return 0;
  }
  if (faults.skip[index] > 0) {
    --faults.skip[index];
    return 0;
  }
  --faults.remaining[index];
  errno = faults.error[index];
  return 1;
}

static void reset_faults(void) {
  faults = (struct fault_state){0};
  faults.fcntl_fail_command = -1;
  faults.cell_lock_free_value = 1;
}

/* Fixtures must disagree with the device of the directory they describe, so
 * they flip the low device bit.  The explicit unsigned cast keeps the bitwise
 * operand unsigned on every target. */
// NOLINTNEXTLINE(misc-include-cleaner): <sys/types.h> provides dev_t; the macOS SDK header model does not map it
static void flip_device_id(dev_t *device) {
  // NOLINTNEXTLINE(misc-include-cleaner): same dev_t cast as the declaration
  *device = (dev_t)((uint64_t)*device ^ 1U);
}

/* The test process is single-threaded and fixes its environment before any
 * channel exists, so these wrappers hold the only unsynchronised environment
 * access in the harness. */
static void test_env_set(const char *name, const char *value) {
  // NOLINTNEXTLINE(misc-include-cleaner,concurrency-mt-unsafe): <stdlib.h> declares setenv (the macOS SDK model does not map it); the single-threaded test process fixes its environment before any thread starts
  (void)setenv(name, value, 1);
}

static void test_env_unset(const char *name) {
  // NOLINTNEXTLINE(misc-include-cleaner,concurrency-mt-unsafe): <stdlib.h> declares unsetenv (the macOS SDK model does not map it); same single-threaded test process
  (void)unsetenv(name);
}

static const char *test_env_get(const char *name) {
  // NOLINTNEXTLINE(misc-include-cleaner,concurrency-mt-unsafe): <stdlib.h> declares getenv (the macOS SDK model does not map it); same single-threaded test process
  return getenv(name);
}

/* Make the next call of the interposed entry point fail with the given errno
 * code.  Every test injects a single failure, so the budget is not a
 * parameter; a test that needs a retry budget sets it on the state directly. */
static void arm(enum fault_index index, int error) {
  faults.remaining[index] = 1;
  faults.error[index] = error;
  faults.skip[index] = 0;
}

/* Ignore the first matching call, then fail the next one. */
static void arm_after(enum fault_index index, int error) {
  faults.remaining[index] = 1;
  faults.error[index] = error;
  faults.skip[index] = 1;
}

int test_open(const char *path, int flags, ...) {
  if (take_fault(FAULT_OPEN)) {
    return -1;
  }
  mode_t mode = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_CREAT
  if ((((unsigned)flags & (unsigned)O_CREAT)) != 0U) {
    va_list args = {0};
    va_start(args, flags);
    mode = (mode_t)va_arg(args, int);
    va_end(args);
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to open
  return open(path, flags, mode);
}

int test_openat(int dir_fd, const char *path, int flags, ...) {
  if (take_fault(FAULT_OPENAT)) {
    return -1;
  }
  mode_t mode = 0;
  if ((((unsigned)flags & (unsigned)O_CREAT)) != 0U) {
    va_list args = {0};
    va_start(args, flags);
    mode = (mode_t)va_arg(args, int);
    va_end(args);
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to openat
  return openat(dir_fd, path, flags, mode);
}

int test_close(int descriptor) { return close(descriptor); }

ssize_t test_read(int descriptor, void *buf, size_t count) {
  if (faults.read_zero_remaining > 0) {
    if (faults.skip[FAULT_READ] > 0) {
      --faults.skip[FAULT_READ];
    } else {
      --faults.read_zero_remaining;
      zero_bytes(buf, count);
      return (ssize_t)count;
    }
  }
  if (take_fault(FAULT_READ)) {
    return faults.error[FAULT_READ] == 0 ? 0 : -1;
  }
  return read(descriptor, buf, count);
}

ssize_t test_pread(int descriptor, void *buf, size_t count, off_t offset) {
  if (faults.pread_remaining > 0) {
    --faults.pread_remaining;
    size_t copied = count < faults.pread_size ? count : faults.pread_size;
    copy_bytes(buf, copied, faults.pread_bytes);
    return (ssize_t)copied;
  }
  if (take_fault(FAULT_PREAD)) {
    return faults.error[FAULT_PREAD] == 0 ? 0 : -1;
  }
  return pread(descriptor, buf, count, offset);
}

ssize_t test_pwrite(int descriptor, const void *buf, size_t count,
                    off_t offset) {
  if (take_fault(FAULT_PWRITE)) {
    return faults.error[FAULT_PWRITE] == 0 ? 0 : -1;
  }
  return pwrite(descriptor, buf, count, offset);
}

int test_fstat(int descriptor, struct stat *metadata) {
  if (take_fault(FAULT_FSTAT)) {
    return -1;
  }
  if (faults.stat_sequence_remaining > 0) {
    int index = 2 - faults.stat_sequence_remaining;
    --faults.stat_sequence_remaining;
    *metadata = faults.stat_sequence[index];
    return 0;
  }
  if (faults.stat_remaining > 0) {
    --faults.stat_remaining;
    *metadata = faults.stat;
    return 0;
  }
  return fstat(descriptor, metadata);
}

int test_fstatat(int dir_fd, const char *path, struct stat *metadata,
                 int flags) {
  if (take_fault(FAULT_FSTATAT)) {
    return -1;
  }
  if (faults.fstatat_remaining > 0) {
    --faults.fstatat_remaining;
    *metadata = faults.fstatat;
    return 0;
  }
  return fstatat(dir_fd, path, metadata, flags);
}

int test_stat(const char *path, struct stat *metadata) {
  if (take_fault(FAULT_STAT)) {
    return -1;
  }
  if (faults.path_stat_remaining > 0) {
    --faults.path_stat_remaining;
    *metadata = faults.path_stat;
    return 0;
  }
  return stat(path, metadata);
}

int test_mkdir(const char *path, mode_t mode) {
  if (take_fault(FAULT_MKDIR)) {
    return -1;
  }
  return mkdir(path, mode);
}

int test_ftruncate(int descriptor, off_t length) {
  if (take_fault(FAULT_FTRUNCATE)) {
    return -1;
  }
  return ftruncate(descriptor, length);
}

int test_fsync(int descriptor) {
  if (take_fault(FAULT_FSYNC)) {
    return -1;
  }
  return fsync(descriptor);
}

int test_flock(int descriptor, int operation) {
  if (take_fault(FAULT_FLOCK)) {
    return -1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to flock
  return flock(descriptor, operation);
}

void *test_mmap(void *address, size_t length, int protection, int flags,
                int descriptor, off_t offset) {
  if (take_fault(FAULT_MMAP)) {
    return MAP_FAILED;
  }
  return mmap(address, length, protection, flags, descriptor, offset);
}

void *test_malloc(size_t size) {
  if (take_fault(FAULT_MALLOC)) {
    return NULL;
  }
  return malloc(size);
}

void *test_calloc(size_t count, size_t size) {
  if (take_fault(FAULT_CALLOC)) {
    return NULL;
  }
  return calloc(count, size);
}

int test_getpwuid_r(uid_t uid, struct passwd *entry, char *buf, size_t buflen,
                    struct passwd **result) {
  if (take_fault(FAULT_GETPWUID)) {
    return faults.error[FAULT_GETPWUID];
  }
  if (faults.password_remaining > 0) {
    --faults.password_remaining;
    if (faults.password_result_null != 0) {
      *result = NULL;
      return 0;
    }
    if (faults.password_empty != 0) {
      faults.password.pw_dir = (char *)"";
    } else if (faults.password_dir_null != 0) {
      faults.password.pw_dir = NULL;
    }
    *result = &faults.password;
    return 0;
  }
  return getpwuid_r(uid, entry, buf, buflen, result);
}

long test_sysconf(int name) {
  if (faults.sysconf_remaining > 0) {
    --faults.sysconf_remaining;
    return (long)faults.sysconf_value;
  }
  return sysconf(name);
}

int test_fstatfs(int descriptor, struct statfs *status) {
  if (take_fault(FAULT_FSTATFS)) {
    return -1;
  }
  if (faults.statfs_skip > 0) {
    --faults.statfs_skip;
    return fstatfs(descriptor, status);
  }
  if (faults.statfs_remaining > 0) {
    --faults.statfs_remaining;
    *status = faults.statfs;
    return 0;
  }
  return fstatfs(descriptor, status);
}

int test_clock_gettime(clockid_t clock_id, struct timespec *value) {
  if (take_fault(FAULT_CLOCK)) {
    return -1;
  }
  if (faults.clock_remaining > 0) {
    --faults.clock_remaining;
    value->tv_sec = (time_t)(faults.clock_ms / TEST_CLOCK_MS_PER_SECOND);
    value->tv_nsec =
        (faults.clock_ms % TEST_CLOCK_MS_PER_SECOND) * TEST_NS_PER_MS;
    faults.clock_ms += faults.clock_step;
    return 0;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to clock_gettime
  return clock_gettime(clock_id, value);
}

int test_shm_open(const char *name, int flags, mode_t mode) {
  if (take_fault(FAULT_SHM_OPEN)) {
    return -1;
  }
  return shm_open(name, flags, mode);
}

int test_shm_unlink(const char *name) {
  if (take_fault(FAULT_SHM_UNLINK)) {
    return -1;
  }
  return shm_unlink(name);
}

static int
    test_atfork_should_fail; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): test seam toggled by the atfork test

int test_pthread_atfork(void (*prepare)(void), void (*parent)(void),
                        void (*child)(void)) {
  if (test_atfork_should_fail != 0) {
    return ENOMEM;
  }
  return pthread_atfork(prepare, parent, child);
}

int test_vsnprintf(char *buf, size_t cap, const char *format, va_list args) {
  if (faults.format_skip > 0) {
    --faults.format_skip;
  } else if (take_fault(FAULT_FORMAT)) {
    return faults.format_result;
  }
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif
  // The interposer forwards the caller's format to the real formatter, so clang
  // cannot check it as a literal and needs the suppression above; GCC does not
  // diagnose a forwarded va_list format, so it needs nothing here.  The
  // parenthesised spelling also keeps the fortified wrapper out of the way,
  // matching the production call site.
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): test interposer forwards the caller's checked size; there is no Annex-K replacement to call instead
  int result = (vsnprintf)(buf, cap, format, args);
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
  return result;
}

/* Copy text into dst, refusing to truncate.  The harness composes paths whose
 * total length the compiler cannot bound, and a silent truncation would make a
 * check pass against the wrong path. */
static bool copy_text(char *dst, size_t cap, const char *src) {
  const size_t length = strlen(src);
  if (length + 1U > cap) {
    return false;
  }
  copy_bytes(dst, length, src);
  dst[length] = '\0';
  return true;
}

/* Compose "<dir>/<name>" into dst, refusing to truncate. */
static bool join_path(char *dst, size_t cap, const char *dir,
                      const char *name) {
  const size_t dir_length = strlen(dir);
  const size_t name_length = strlen(name);
  const size_t total = dir_length + name_length + 2U;
  if (total < dir_length || total > cap) {
    return false;
  }
  copy_bytes(dst, dir_length, dir);
  dst[dir_length] = '/';
  copy_bytes(dst + dir_length + 1U, name_length, name);
  dst[dir_length + name_length + 1U] = '\0';
  return true;
}

/* Render the "/mpmc-internals-<pid>" share name without a formatted write, so
 * the harness needs no printf-family call of its own and the analyzer has no
 * Annex-K finding to report. */
static bool format_unique_name(char *destination, size_t cap) {
  static const char prefix[] = "/mpmc-internals-";
  char digits[TEST_DIGITS_MAX];
  size_t digit_count = 0U;
  unsigned long value = (unsigned long)getpid();
  do {
    digits[digit_count] = (char)('0' + (int)(value % TEST_DECIMAL_BASE));
    ++digit_count;
    value /= TEST_DECIMAL_BASE;
  } while (value != 0U);
  const size_t prefix_length = sizeof(prefix) - 1U;
  const size_t total = prefix_length + digit_count + 1U;
  if (total < digit_count || total > cap) {
    return false;
  }
  copy_bytes(destination, prefix_length, prefix);
  for (size_t index = 0U; index < digit_count; ++index) {
    destination[prefix_length + index] = digits[digit_count - 1U - index];
  }
  destination[total - 1U] = '\0';
  return true;
}

int test_fcntl(int descriptor, int command, ...) {
  int argument = 0;
  va_list args = {0};
  va_start(args, command);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to F_SETFD/F_SETFL/F_DUPFD
  if (command == F_SETFD || command == F_SETFL || command == F_DUPFD) {
    argument = va_arg(args, int);
  }
  va_end(args);
  if ((faults.fcntl_fail_command < 0 || faults.fcntl_fail_command == command) &&
      take_fault(FAULT_FCNTL)) {
    return -1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to fcntl
  return fcntl(descriptor, command, argument);
}

#if defined(__APPLE__)
int test_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp,
                      size_t newlen) {
  if (take_fault(FAULT_SYSCONF)) {
    return -1;
  }
  if (faults.sysctl_zero_length_remaining > 0) {
    --faults.sysctl_zero_length_remaining;
    if (oldp == NULL && oldlenp != NULL) {
      *oldlenp = 0;
    }
    return 0;
  }
  return sysctlbyname(name, oldp, oldlenp, newp, newlen);
}
#endif

static int test_cell_lock_free(void) { return faults.cell_lock_free_value; }

#define CHECK_STATUS_FROM_ERRNO(error, expected)                               \
  do {                                                                         \
    CHECK(mpmc_shm_status_from_errno(error) == (expected));                    \
  } while (0)

struct status_case {
  int error;
  int expected;
};

static void test_status_from_errno(void) {
  static const struct status_case cases[] = {
      {0, MPMC_SHM_OK},
      {ENOENT, MPMC_SHM_NOT_FOUND},
      {EEXIST, MPMC_SHM_NAME_COLLISION},
      {EACCES, MPMC_SHM_PERMISSION},
      {EPERM, MPMC_SHM_PERMISSION},
      {ENOSPC, MPMC_SHM_NO_SPACE},
      {ENOMEM, MPMC_SHM_NO_SPACE},
      {ENAMETOOLONG, MPMC_SHM_INVALID_NAME},
      {ETIMEDOUT, MPMC_SHM_TIMEOUT},
      {EWOULDBLOCK, MPMC_SHM_BUSY},
      {ENOSYS, MPMC_SHM_UNSUPPORTED},
      {EIO, MPMC_SHM_IO},
#ifdef EDQUOT
      {EDQUOT, MPMC_SHM_NO_SPACE},
#endif
      {ENOTSUP, MPMC_SHM_UNSUPPORTED},
#if defined(EOPNOTSUPP) && (!defined(ENOTSUP) || EOPNOTSUPP != ENOTSUP)
      {EOPNOTSUPP, MPMC_SHM_UNSUPPORTED},
#endif
#if EAGAIN != EWOULDBLOCK
      {EAGAIN, MPMC_SHM_BUSY},
#endif
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    CHECK(mpmc_shm_status_from_errno(cases[i].error) == cases[i].expected);
  }
}

static void test_checked_arithmetic(void) {
  uint64_t out = 0;
  CHECK(mpmc_shm_add_u64(UINT64_MAX, 1, &out) == 0);
  CHECK(mpmc_shm_add_u64(UINT64_MAX - 1, 1, &out) == 1);
  CHECK(out == UINT64_MAX);
  CHECK(mpmc_shm_mul_u64(0, UINT64_MAX, &out) == 1);
  CHECK(out == 0);
  CHECK(mpmc_shm_mul_u64(UINT64_MAX, 2, &out) == 0);
  CHECK(mpmc_shm_mul_u64(UINT64_MAX, 1, &out) == 1);
  CHECK(out == UINT64_MAX);
}

static void test_sleep_and_clock(void) {
  mpmc_shm_sleep_ms(0);
  mpmc_shm_sleep_ms(TEST_SLEEP_MS);
  CHECK(mpmc_shm_now_ms() != 0);
  arm(FAULT_CLOCK, EINVAL);
  CHECK(mpmc_shm_now_ms() == 0);
}

static void test_random_bytes_failures(void) {
  uint8_t bytes[TEST_RANDOM_BYTES];
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 1);
  CHECK(mpmc_shm_random_bytes(bytes, 0) == 1);
  arm(FAULT_OPEN, EACCES);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 0);
  arm(FAULT_READ, EINTR);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 1);
  arm(FAULT_READ, EIO);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 0);
  arm(FAULT_READ, 0);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 0);
}

static void check_private_directory_metadata(void) {
  struct stat metadata;
  zero_bytes(&metadata, sizeof(metadata));
  metadata.st_uid = geteuid();
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/stat.h> to S_IFDIR
  metadata.st_mode = S_IFDIR | TEST_MODE_DIR_PRIVATE;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 1);
  metadata.st_mode = S_IFDIR | TEST_MODE_DIR_SHARED;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/stat.h> to S_IFREG
  metadata.st_mode = S_IFREG | TEST_MODE_DIR_PRIVATE;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
  metadata.st_mode = S_IFDIR | 0000;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
  metadata.st_mode = S_IFDIR | TEST_MODE_DIR_PRIVATE;
  metadata.st_uid = geteuid() + 1;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
}

static void check_private_file_metadata(void) {
  struct stat metadata;
  zero_bytes(&metadata, sizeof(metadata));
  metadata.st_uid = geteuid();
  metadata.st_nlink = 1;
  metadata.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  CHECK(mpmc_shm_file_is_private(&metadata) == 1);
  metadata.st_nlink = 2;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_nlink = 1;
  metadata.st_mode = S_IFREG | TEST_MODE_FILE_SHARED;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_mode = S_IFDIR | TEST_MODE_FILE_PRIVATE;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_mode = S_IFREG | TEST_MODE_FILE_READ_ONLY;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  metadata.st_uid = geteuid() + 1;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
}

static void test_private_metadata(void) {
  check_private_directory_metadata();
  check_private_file_metadata();
}

static void test_filesystem_failure(void) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_RDONLY
  int descriptor = open("/dev/null", O_RDONLY);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_filesystem_is_local(descriptor) == 1);
  arm(FAULT_FSTATFS, EIO);
  CHECK(mpmc_shm_filesystem_is_local(descriptor) == 0);
  faults.statfs.f_flags = 0;
  faults.statfs_remaining = 1;
  CHECK(mpmc_shm_filesystem_is_local(descriptor) == 0);
  close(descriptor);
}

static int make_temp_file(void) {
  char path[] = "/tmp/mpmc-internals-XXXXXX";
  int descriptor = mkstemp(path);
  if (descriptor >= 0) {
    (void)unlink(path);
  }
  return descriptor;
}

static void check_exact_read_failures(int descriptor, uint8_t *buffer) {
  arm(FAULT_PREAD, EINTR);
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, TEST_IO_BYTES, 0) == 1);
  arm(FAULT_PREAD, EIO);
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, TEST_IO_BYTES, 0) == 0);
  arm(FAULT_PREAD, 0);
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, TEST_IO_BYTES, 0) == 0);
}

static void check_exact_write_failures(int descriptor, uint8_t *buffer) {
  arm(FAULT_PWRITE, EINTR);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, TEST_IO_BYTES, 0) == 1);
  arm(FAULT_PWRITE, EIO);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, TEST_IO_BYTES, 0) == 0);
  arm(FAULT_PWRITE, 0);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, TEST_IO_BYTES, 0) == 0);
}

static void test_exact_io_failures(void) {
  uint8_t buffer[TEST_IO_BYTES] = {0};
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(pwrite(descriptor, buffer, sizeof(buffer), 0) ==
        (ssize_t)sizeof(buffer));
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, 0, 0) == 1);
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, sizeof(buffer), 0) == 1);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, 0, 0) == 1);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, sizeof(buffer), 0) == 1);
  check_exact_read_failures(descriptor, buffer);
  check_exact_write_failures(descriptor, buffer);
  close(descriptor);

  CHECK(mpmc_shm_read_exact_at(-1, buffer, sizeof(buffer), 0) == 0);
  CHECK(mpmc_shm_write_exact_at(-1, buffer, sizeof(buffer), 0) == 0);
}

static void test_try_lock_outcomes(void) {
  int descriptor = open("/dev/null", O_RDONLY);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_try_lock_exclusive(descriptor) == 0);
  CHECK(mpmc_shm_try_lock_shared(descriptor) == 0);
  arm(FAULT_FLOCK, EINTR);
  CHECK(mpmc_shm_try_lock_exclusive(descriptor) == 0);
  arm(FAULT_FLOCK, EWOULDBLOCK);
  CHECK(mpmc_shm_try_lock_exclusive(descriptor) == -EWOULDBLOCK);
  arm(FAULT_FLOCK, EBADF);
  CHECK(mpmc_shm_try_lock_exclusive(descriptor) == -EBADF);
  close(descriptor);
}

static void test_lock_timeout_outcomes(void) {
  int descriptor = open("/dev/null", O_RDONLY);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to LOCK_EX
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 0}) == 0);
  arm(FAULT_FLOCK, EWOULDBLOCK);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 0}) ==
        -ETIMEDOUT);
  arm(FAULT_FLOCK, EBADF);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 0}) ==
        -EBADF);
  arm(FAULT_FLOCK, EINTR);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 0}) ==
        -ETIMEDOUT);
  arm(FAULT_FLOCK, EINTR);
  CHECK(mpmc_shm_lock_timeout(
            (lock_request){descriptor, LOCK_EX, TEST_LOCK_TIMEOUT_MS}) == 0);
  arm(FAULT_FLOCK, EWOULDBLOCK);
  CHECK(mpmc_shm_lock_timeout(
            (lock_request){descriptor, LOCK_EX, TEST_LOCK_TIMEOUT_MS}) == 0);
  close(descriptor);
}

static void test_name_validation(void) {
  CHECK(mpmc_shm_validate_name(NULL) == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_validate_name("") == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_validate_name(".") == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_validate_name("..") == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_validate_name(".a") == MPMC_SHM_OK);
  CHECK(mpmc_shm_validate_name("ab") == MPMC_SHM_OK);
  CHECK(mpmc_shm_validate_name("a/b") == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_validate_name("a") == MPMC_SHM_OK);
}

static void test_layout_edge_cases(void) {
  mpmc_shm_layout layout;
  CHECK(mpmc_shm_compute_layout(2, 64, NULL) == MPMC_SHM_INVALID_CONFIG);
  CHECK(mpmc_shm_compute_layout(0, 64, &layout) == MPMC_SHM_INVALID_CONFIG);
  CHECK(mpmc_shm_compute_layout(1, 64, &layout) == MPMC_SHM_INVALID_CONFIG);
  CHECK(mpmc_shm_compute_layout(3, 64, &layout) == MPMC_SHM_INVALID_CONFIG);
  CHECK(mpmc_shm_compute_layout(2, 0, &layout) == MPMC_SHM_INVALID_CONFIG);
  CHECK(mpmc_shm_compute_layout(2, MPMC_SHM_MAX_SLOT_SIZE + 1, &layout) ==
        MPMC_SHM_INVALID_CONFIG);
  CHECK(mpmc_shm_compute_layout(MPMC_SHM_MAX_SLOTS, 64, &layout) ==
        MPMC_SHM_OK);
  CHECK(mpmc_shm_compute_layout(MPMC_SHM_MAX_SLOTS, MPMC_SHM_MAX_SLOT_SIZE,
                                &layout) == MPMC_SHM_INVALID_CONFIG);
}

static void test_validate_config_edges(void) {
  mpmc_shm_layout layout;
  mpmc_shm_config config;
  zero_bytes(&config, sizeof(config));
  config.size = 0;
  CHECK(mpmc_shm_validate_config(&config, &layout) == MPMC_SHM_INVALID_CONFIG);
  config.size = (uint32_t)sizeof(config);
  config.peers = MPMC_SHM_PEERS_NONE;
  CHECK(mpmc_shm_validate_config(&config, &layout) ==
        MPMC_SHM_TRUST_NOT_DECLARED);
  // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a deliberately out-of-range peers value exercises the validation guard
  config.peers = (mpmc_shm_peers)TEST_INVALID_PEERS;
  CHECK(mpmc_shm_validate_config(&config, &layout) == MPMC_SHM_INVALID_CONFIG);
  config.peers = MPMC_SHM_PEERS_SAME_UID;
  config.slots = 2;
  config.slot_size = TEST_SLOT_SIZE;
  CHECK(mpmc_shm_validate_config(&config, &layout) == MPMC_SHM_OK);
  CHECK(mpmc_shm_validate_config(NULL, &layout) == MPMC_SHM_INVALID_CONFIG);
}

static void test_live_and_recovery_validation(void) {
  mpmc_shm_live_record record;
  zero_bytes(&record, sizeof(record));
  record.state = MPMC_SHM_LIVE_CREATING;
  record.checksum = mpmc_shm_live_checksum(&record);
  CHECK(mpmc_shm_live_record_valid(&record) == 1);
  record.state = 0;
  CHECK(mpmc_shm_live_record_valid(&record) == 0);
  record.state = MPMC_SHM_LIVE_REMOVED + 1;
  CHECK(mpmc_shm_live_record_valid(&record) == 0);
  record.state = MPMC_SHM_LIVE_COMMITTED;
  CHECK(mpmc_shm_live_record_valid(&record) == 0);

  mpmc_shm_recovery_witness witness;
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES] = {1};
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES] = {2};
  mpmc_shm_recovery_witness_set(&witness, live_nonce, anchor_nonce,
                                TEST_WITNESS_EPOCH);
  CHECK(mpmc_shm_recovery_witness_valid(&witness) == 1);
  witness.version = 0;
  CHECK(mpmc_shm_recovery_witness_valid(&witness) == 0);
  witness.version = MPMC_SHM_RECOVERY_VERSION;
  witness.checksum ^= 1U;
  CHECK(mpmc_shm_recovery_witness_valid(&witness) == 0);
}

static void test_recovery_witness_write_failure(void) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_RDWR
  int descriptor = open("/dev/zero", O_RDWR);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES] = {1};
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES] = {2};
  arm(FAULT_MMAP, ENOMEM);
  CHECK(mpmc_shm_write_recovery_witness(descriptor, live_nonce, anchor_nonce,
                                        TEST_WITNESS_EPOCH) == 0);
  close(descriptor);
}

static void test_atomic_backend_class(void) {
  faults.cell_lock_free_value = 0;
  CHECK(mpmc_shm_atomic_backend_class() == MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE);
  faults.cell_lock_free_value = 1;
  CHECK(mpmc_shm_atomic_backend_class() != MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE);
}

static void check_shm_fd_description(void) {
  uint64_t size = 0;
  CHECK(mpmc_shm_validate_shm_fd(-1, &size) == MPMC_SHM_IO);
  int descriptor = open("/dev/null", O_RDONLY);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_PERMISSION);
  close(descriptor);
}

static void check_cloexec_failures(int descriptor) {
  CHECK(mpmc_shm_set_cloexec(descriptor) == 1);
  CHECK(mpmc_shm_set_cloexec(-1) == 0);
  arm(FAULT_FCNTL, EBADF);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to F_GETFD
  faults.fcntl_fail_command = F_GETFD;
  CHECK(mpmc_shm_set_cloexec(descriptor) == 0);
  arm(FAULT_FCNTL, EBADF);
  faults.fcntl_fail_command = F_SETFD;
  CHECK(mpmc_shm_set_cloexec(descriptor) == 0);
}

static void test_fd_helpers(void) {
  check_shm_fd_description();
  int descriptor = open("/dev/null", O_RDWR);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_map(descriptor, 0) == MAP_FAILED);
  CHECK(mpmc_shm_map(descriptor, UINT64_MAX) == MAP_FAILED);
  check_cloexec_failures(descriptor);
  CHECK(mpmc_shm_shm_fd_still_named(-1, "/none") == 0);
  CHECK(mpmc_shm_open_existing("") == -1);
  close(descriptor);
}

static void check_home_directory_sysconf_budget(char *path, size_t capacity) {
  faults.sysconf_value = 1;
  faults.sysconf_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, capacity) == 1);
  faults.sysconf_value = (1U << (MPMC_SHM_MAP_MAX_SHIFT + 1U));
  faults.sysconf_remaining = 1;
  arm(FAULT_GETPWUID, ERANGE);
  CHECK(mpmc_shm_home_directory(path, capacity) == 0);
  faults.sysconf_value = MPMC_SHM_MIN_MAP_BYTES;
  faults.sysconf_remaining = 1;
  arm(FAULT_GETPWUID, ERANGE);
  faults.remaining[FAULT_GETPWUID] = MPMC_SHM_MAP_RETRIES;
  CHECK(mpmc_shm_home_directory(path, capacity) == 0);
}

static void check_home_directory_whoami_retries(char *path, size_t capacity) {
  arm(FAULT_GETPWUID, EIO);
  CHECK(mpmc_shm_home_directory(path, capacity) == 0);
  arm(FAULT_GETPWUID, ERANGE);
  CHECK(mpmc_shm_home_directory(path, capacity) == 1);
}

static void check_home_directory_password_edges(char *path, size_t capacity) {
  faults.password.pw_dir = (char *)"";
  faults.password_empty = 1;
  faults.password_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, capacity) == 0);
  faults.password_empty = 0;
  faults.password_result_null = 1;
  faults.password_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, capacity) == 0);
  faults.password_result_null = 0;
  faults.password_dir_null = 1;
  faults.password_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, capacity) == 0);
  faults.password_dir_null = 0;
  faults.sysconf_value = -1;
  faults.sysconf_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, capacity) == 1);
}

static void test_home_directory(void) {
  char path[MPMC_SHM_PATH_MAX] = {0};
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 1);
  CHECK(path[0] == '/');
  CHECK(mpmc_shm_home_directory(path, 0) == 0);
  arm(FAULT_MALLOC, ENOMEM);
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  check_home_directory_whoami_retries(path, sizeof(path));
  check_home_directory_sysconf_budget(path, sizeof(path));
  check_home_directory_password_edges(path, sizeof(path));
}

static void check_anchor_root_from_tmpdir(char *out, size_t capacity) {
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  test_env_unset("TEST_TMPDIR");
  CHECK(mpmc_shm_test_anchor_root(out, capacity) == 0);
  test_env_set("TEST_TMPDIR", "/tmp/x");
  CHECK(mpmc_shm_test_anchor_root(out, capacity) == 1);
  CHECK(strcmp(out, "/tmp/x/mpmc-anchor") == 0);
  CHECK(mpmc_shm_test_anchor_root(out, 4) == -1);
}

static void check_anchor_root_from_override(char *out, size_t capacity) {
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "relative");
  CHECK(mpmc_shm_test_anchor_root(out, capacity) == -1);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "/abs");
  CHECK(mpmc_shm_test_anchor_root(out, capacity) == 1);
  CHECK(strcmp(out, "/abs") == 0);
  CHECK(mpmc_shm_test_anchor_root(out, 4) == -1);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "");
  test_env_set("TEST_TMPDIR", "");
  CHECK(mpmc_shm_test_anchor_root(out, capacity) == 0);
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  test_env_unset("TEST_TMPDIR");
}

static void test_anchor_root_override(void) {
  char out[TEST_BUFFER_BYTES] = {0};
  check_anchor_root_from_tmpdir(out, sizeof(out));
  check_anchor_root_from_override(out, sizeof(out));
}

static void test_anchor_dir_path_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_OK);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "relative");
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_IO);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "/tmp/mpmc-anchor-abs");
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_OK);
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  CHECK(mpmc_shm_anchor_dir_path(dir, 4) == MPMC_SHM_IO);
  arm(FAULT_MALLOC, ENOMEM);
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_IO);
}

static void test_build_names_edges(void) {
  mpmc_shm_anchor_info info;
  mpmc_shm_names names;
  zero_bytes(&info, sizeof(info));
  zero_bytes(&names, sizeof(names));
  CHECK(copy_text(info.anchor_path, sizeof(info.anchor_path),
                  "/tmp/mpmc-anchor"));
  CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_OK);
  CHECK(names.shm[0] == '/');
#if defined(__APPLE__)
  arm(FAULT_SYSCONF, EIO);
  CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_UNSUPPORTED);
#else
  arm(FAULT_OPEN, ENOENT);
  CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_UNSUPPORTED);
#endif
}

static void test_namespace_discriminator_edges(void) {
  uint8_t discriminator[MPMC_SHM_DISCRIMINATOR_BYTES];
  size_t length = 0;
  CHECK(mpmc_shm_namespace_discriminator(discriminator, sizeof(discriminator),
                                         &length) == 1);
  CHECK(length != 0);
  CHECK(mpmc_shm_namespace_discriminator(discriminator, 0, &length) == 0);
#if defined(__APPLE__)
  arm(FAULT_SYSCONF, EIO);
  CHECK(mpmc_shm_namespace_discriminator(discriminator, sizeof(discriminator),
                                         &length) == 0);
  arm_after(FAULT_SYSCONF, EIO);
  CHECK(mpmc_shm_namespace_discriminator(discriminator, sizeof(discriminator),
                                         &length) == 0);
  faults.sysctl_zero_length_remaining = 1;
  CHECK(mpmc_shm_namespace_discriminator(discriminator, sizeof(discriminator),
                                         &length) == 0);
#else
  arm(FAULT_OPEN, ENOENT);
  CHECK(mpmc_shm_namespace_discriminator(discriminator, sizeof(discriminator),
                                         &length) == 0);
#endif
}

static int make_temp_dir(char *path, size_t capacity) {
  const char *base = test_env_get("TEST_TMPDIR");
  if (base == NULL || base[0] == '\0') {
    base = "/tmp";
  }
  if (!join_path(path, capacity, base, "mpmc-internals-XXXXXX")) {
    return 0;
  }
  return mkdtemp(path) != NULL;
}

static int open_private_file(const char *dir, const char *name, int mode) {
  char path[MPMC_SHM_PATH_MAX];
  if (!join_path(path, sizeof(path), dir, name)) {
    return -1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_CLOEXEC
  return open(path, O_RDWR | O_CREAT | O_CLOEXEC, mode);
}

static int open_anchor_directory(const char *dir) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_DIRECTORY
  return open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

/* Create a sidecar through the production open path, keep its metadata in
 * metadata, and close it again. */
static int create_private_file(const char *dir, const char *name,
                               struct stat *metadata) {
  int descriptor = open_private_file(dir, name, TEST_MODE_FILE_PRIVATE);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    CHECK(fstat(descriptor, metadata) == 0);
    close(descriptor);
  }
  return descriptor;
}

static int expect_sidecar_created(int dir_fd, const char *name) {
  int descriptor = mpmc_shm_open_sidecar(dir_fd, name);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  return descriptor;
}

static void check_sidecar_open_rejections(int dir_fd) {
  CHECK(mpmc_shm_open_sidecar(-1, "sidecar") == -EBADF);
  (void)expect_sidecar_created(dir_fd, "sidecar");
  CHECK(mpmc_shm_open_sidecar(dir_fd, "missing/child") == -ENOENT);
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-fstat") == -EIO);
}

static void check_sidecar_open_permission_edges(const char *dir, int dir_fd) {
  int loose = open_private_file(dir, "loose", TEST_MODE_FILE_SHARED);
  CHECK(loose >= 0);
  if (loose >= 0) {
    close(loose);
  }
  CHECK(mpmc_shm_open_sidecar(dir_fd, "loose") == -EPERM);
  faults.statfs.f_flags = 0;
  faults.statfs_remaining = 1;
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-local") == -EPERM);
}

static void check_sidecar_open_stat_retry_edges(int dir_fd) {
  arm(FAULT_FSTATAT, EIO);
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-fstatat") == -EIO);
  arm(FAULT_FSTATAT, ENOENT);
  faults.remaining[FAULT_FSTATAT] = MPMC_SHM_SIDECAR_RETRIES;
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-enoent") == -EIO);
}

/* A stat that disagrees with the descriptor on the inode must not be trusted:
 * the helper retries and then accepts the descriptor's own metadata instead of
 * the raced path. */
static void check_sidecar_inode_mismatch(const char *dir, int dir_fd) {
  struct stat metadata;
  zero_bytes(&metadata, sizeof(metadata));
  (void)create_private_file(dir, "sidecar-mismatch", &metadata);
  faults.fstatat = metadata;
  faults.fstatat.st_ino ^= 1U;
  faults.fstatat_remaining = 1;
  (void)expect_sidecar_created(dir_fd, "sidecar-mismatch");
}

/* The same disagreement on the device id is rejected the same way. */
static void check_sidecar_device_mismatch(const char *dir, int dir_fd) {
  struct stat metadata;
  zero_bytes(&metadata, sizeof(metadata));
  (void)create_private_file(dir, "sidecar-devmismatch", &metadata);
  faults.fstatat = metadata;
  flip_device_id(&faults.fstatat.st_dev);
  faults.fstatat_remaining = 1;
  (void)expect_sidecar_created(dir_fd, "sidecar-devmismatch");
}

static void test_open_sidecar_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  int dir_fd = open_anchor_directory(dir);
  CHECK(dir_fd >= 0);
  if (dir_fd < 0) {
    return;
  }
  check_sidecar_open_rejections(dir_fd);
  check_sidecar_open_permission_edges(dir, dir_fd);
  check_sidecar_open_stat_retry_edges(dir_fd);
  check_sidecar_inode_mismatch(dir, dir_fd);
  check_sidecar_device_mismatch(dir, dir_fd);
  close(dir_fd);
  (void)unlink(dir);
}

static int revalidate_sidecar(int descriptor, int dir_fd, const char *name) {
  return mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd}, name);
}

static void check_revalidate_sidecar_failures(const char *dir, int descriptor,
                                              int dir_fd) {
  arm(FAULT_FSTAT, EIO);
  CHECK(revalidate_sidecar(descriptor, dir_fd, "sidecar") == 0);
  faults.statfs.f_flags = 0;
  faults.statfs_remaining = 1;
  CHECK(revalidate_sidecar(descriptor, dir_fd, "sidecar") == 0);
  int loose = open_private_file(dir, "loose", TEST_MODE_FILE_SHARED);
  CHECK(loose >= 0);
  if (loose >= 0) {
    CHECK(revalidate_sidecar(loose, dir_fd, "loose") == 0);
    close(loose);
  }
}

static void check_revalidate_sidecar_stat_edges(int descriptor, int dir_fd) {
  arm(FAULT_FSTATAT, EIO);
  CHECK(revalidate_sidecar(descriptor, dir_fd, "sidecar") == 0);
  zero_bytes(&faults.fstatat, sizeof(faults.fstatat));
  faults.fstatat.st_mode = S_IFREG | TEST_MODE_FILE_SHARED;
  faults.fstatat.st_uid = geteuid();
  faults.fstatat.st_nlink = 1;
  faults.fstatat_remaining = 1;
  CHECK(revalidate_sidecar(descriptor, dir_fd, "sidecar") == 0);
  struct stat real_sidecar;
  CHECK(fstat(descriptor, &real_sidecar) == 0);
  faults.fstatat = real_sidecar;
  faults.fstatat.st_ino ^= 1U;
  faults.fstatat_remaining = 1;
  CHECK(revalidate_sidecar(descriptor, dir_fd, "sidecar") == 0);
  faults.fstatat = real_sidecar;
  flip_device_id(&faults.fstatat.st_dev);
  faults.fstatat_remaining = 1;
  CHECK(revalidate_sidecar(descriptor, dir_fd, "sidecar") == 0);
}

static void test_revalidate_sidecar_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  int descriptor = open_private_file(dir, "sidecar", TEST_MODE_FILE_PRIVATE);
  CHECK(dir_fd >= 0 && descriptor >= 0);
  if (dir_fd < 0 || descriptor < 0) {
    return;
  }
  CHECK(revalidate_sidecar(descriptor, dir_fd, "sidecar") == 1);
  check_revalidate_sidecar_failures(dir, descriptor, dir_fd);
  check_revalidate_sidecar_stat_edges(descriptor, dir_fd);
  close(descriptor);
  close(dir_fd);
  (void)unlink(dir);
}

static int write_anchor(const char *dir, const uint8_t *bytes, size_t length) {
  char path[MPMC_SHM_PATH_MAX];
  if (!join_path(path, sizeof(path), dir, "anchor")) {
    return 0;
  }
  int descriptor =
      open(path, O_RDWR | O_CREAT | O_CLOEXEC, TEST_MODE_FILE_PRIVATE);
  if (descriptor < 0) {
    return 0;
  }
  int result = pwrite(descriptor, bytes, length, 0) == (ssize_t)length &&
               ftruncate(descriptor, (off_t)length) == 0 &&
               fsync(descriptor) == 0;
  close(descriptor);
  return result;
}

static int setup_anchor(mpmc_shm_anchor_info *info, char *dir, size_t capacity,
                        const uint8_t nonce[MPMC_SHM_NONCE_BYTES]) {
  if (make_temp_dir(dir, capacity) != 1) {
    return -1;
  }
  if (write_anchor(dir, nonce, MPMC_SHM_NONCE_BYTES) == 0) {
    return -1;
  }
  char path[MPMC_SHM_PATH_MAX];
  if (!join_path(path, sizeof(path), dir, "anchor")) {
    return -1;
  }
  int descriptor = open(path, O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    return -1;
  }
  struct stat anchor_stat;
  int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  struct stat dir_stat;
  int valid = dir_fd >= 0 && fstat(dir_fd, &dir_stat) == 0 &&
              fstat(descriptor, &anchor_stat) == 0;
  close(descriptor);
  if (valid == 0) {
    if (dir_fd >= 0) {
      close(dir_fd);
    }
    return -1;
  }
  zero_bytes(info, sizeof(*info));
  CHECK(copy_text(info->dir_path, sizeof(info->dir_path), dir));
  info->dir_dev = dir_stat.st_dev;
  info->dir_ino = dir_stat.st_ino;
  info->anchor_dev = anchor_stat.st_dev;
  info->anchor_ino = anchor_stat.st_ino;
  copy_bytes(info->nonce, MPMC_SHM_NONCE_BYTES, nonce);
  return dir_fd;
}

static void test_open_anchor_dir_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  int descriptor = mpmc_shm_open_anchor_dir(dir);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(mpmc_shm_open_anchor_dir("/nonexistent-mpmc-anchor-dir") == -ENOENT);
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_open_anchor_dir(dir) == -EIO);
  CHECK(chmod(dir, TEST_MODE_DIR_SHARED) == 0);
  CHECK(mpmc_shm_open_anchor_dir(dir) == -EPERM);
  CHECK(chmod(dir, TEST_MODE_DIR_PRIVATE) == 0);
  faults.statfs.f_flags = 0;
  faults.statfs_remaining = 1;
  CHECK(mpmc_shm_open_anchor_dir(dir) == -ENOTSUP);
  (void)unlink(dir);
}

static void check_anchor_open_dir_rejections(const char *dir,
                                             mpmc_shm_anchor_info *info) {
  int dir_fd = -1;
  CHECK(copy_text(info->dir_path, sizeof(info->dir_path),
                  "/nonexistent-mpmc-parent/child"));
  CHECK(mpmc_shm_anchor_open_dir(info, &dir_fd) == MPMC_SHM_NOT_FOUND);
  char file[MPMC_SHM_PATH_MAX];
  CHECK(join_path(file, sizeof(file), dir, "file"));
  int descriptor =
      open(file, O_RDWR | O_CREAT | O_CLOEXEC, TEST_MODE_FILE_PRIVATE);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(copy_text(info->dir_path, sizeof(info->dir_path), file));
  CHECK(mpmc_shm_anchor_open_dir(info, &dir_fd) == MPMC_SHM_IO);
  (void)unlink(file);
}

static void check_anchor_open_dir_accepts(const char *dir,
                                          mpmc_shm_anchor_info *info) {
  int dir_fd = -1;
  CHECK(copy_text(info->dir_path, sizeof(info->dir_path), dir));
  CHECK(mpmc_shm_anchor_open_dir(info, &dir_fd) == MPMC_SHM_OK);
  if (dir_fd >= 0) {
    close(dir_fd);
  }
}

static void check_anchor_open_dir_creates(const char *dir,
                                          mpmc_shm_anchor_info *info) {
  int dir_fd = -1;
  arm_after(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_anchor_open_dir(info, &dir_fd) == MPMC_SHM_IO);
  char subdir[MPMC_SHM_PATH_MAX];
  CHECK(join_path(subdir, sizeof(subdir), dir, "newdir"));
  CHECK(copy_text(info->dir_path, sizeof(info->dir_path), subdir));
  CHECK(mpmc_shm_anchor_open_dir(info, &dir_fd) == MPMC_SHM_OK);
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  CHECK(rmdir(subdir) == 0);
}

static void test_anchor_open_dir_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  mpmc_shm_anchor_info info;
  zero_bytes(&info, sizeof(info));
  check_anchor_open_dir_rejections(dir, &info);
  check_anchor_open_dir_accepts(dir, &info);
  check_anchor_open_dir_creates(dir, &info);
  (void)unlink(dir);
}

static void
check_anchor_open_locked_bad_descriptor(const char *dir,
                                        mpmc_shm_anchor_info *info) {
  int descriptor = -1;
  CHECK(mpmc_shm_anchor_open_locked(info, -1, &descriptor) == MPMC_SHM_IO);
  arm(FAULT_FSTAT, EIO);
  int dir_fd = open_anchor_directory(dir);
  CHECK(dir_fd >= 0);
  if (dir_fd >= 0) {
    CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
          MPMC_SHM_IO);
    close(dir_fd);
  }
}

static void
check_anchor_open_locked_mode_rejections(const char *dir,
                                         mpmc_shm_anchor_info *info) {
  char path[MPMC_SHM_PATH_MAX];
  CHECK(join_path(path, sizeof(path), dir, "anchor"));
  int descriptor =
      open(path, O_RDWR | O_CREAT | O_CLOEXEC, TEST_MODE_FILE_SHARED);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(chmod(path, TEST_MODE_FILE_SHARED) == 0);
  int dir_fd = open_anchor_directory(dir);
  CHECK(dir_fd >= 0);
  if (dir_fd >= 0) {
    CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
          MPMC_SHM_PERMISSION);
    close(dir_fd);
  }
}

/* With the anchor private again the helper still refuses a stat that does not
 * describe the file it opened. */
static void check_anchor_open_locked_stat_edges(const char *dir,
                                                mpmc_shm_anchor_info *info) {
  char path[MPMC_SHM_PATH_MAX];
  CHECK(join_path(path, sizeof(path), dir, "anchor"));
  CHECK(chmod(path, TEST_MODE_FILE_PRIVATE) == 0);
  int descriptor = -1;
  int dir_fd = open_anchor_directory(dir);
  CHECK(dir_fd >= 0);
  if (dir_fd < 0) {
    return;
  }
  faults.statfs.f_flags = 0;
  faults.statfs_remaining = 1;
  CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
        MPMC_SHM_PERMISSION);
  struct stat variant;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to AT_SYMLINK_NOFOLLOW
  CHECK(fstatat(dir_fd, "anchor", &variant, AT_SYMLINK_NOFOLLOW) == 0);
  arm(FAULT_FSTATAT, EIO);
  CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
        MPMC_SHM_MISMATCH);
  faults.fstatat = variant;
  faults.fstatat.st_mode = S_IFREG | TEST_MODE_FILE_SHARED;
  faults.fstatat_remaining = 1;
  CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
        MPMC_SHM_MISMATCH);
  faults.fstatat = variant;
  flip_device_id(&faults.fstatat.st_dev);
  faults.fstatat_remaining = 1;
  CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
        MPMC_SHM_MISMATCH);
  close(dir_fd);
}

/* A second holder of the exclusive lock must exhaust the deadline budget. */
static void check_anchor_open_locked_timeout(const char *dir,
                                             mpmc_shm_anchor_info *info) {
  char path[MPMC_SHM_PATH_MAX];
  CHECK(join_path(path, sizeof(path), dir, "anchor"));
  int dir_fd = open_anchor_directory(dir);
  int holder = open(path, O_RDWR | O_CLOEXEC);
  CHECK(holder >= 0);
  if (dir_fd >= 0 && holder >= 0) {
    int descriptor = -1;
    CHECK(flock(holder, LOCK_EX) == 0);
    faults.clock_ms = 0;
    faults.clock_step = TEST_CLOCK_STEP_MS;
    faults.clock_remaining = TEST_CLOCK_TICKS;
    CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
          MPMC_SHM_TIMEOUT);
    faults.clock_remaining = 0;
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to LOCK_UN
    CHECK(flock(holder, LOCK_UN) == 0);
  }
  if (holder >= 0) {
    close(holder);
  }
  if (dir_fd >= 0) {
    close(dir_fd);
  }
}

static void check_anchor_open_locked_success(const char *dir,
                                             mpmc_shm_anchor_info *info) {
  int dir_fd = open_anchor_directory(dir);
  CHECK(dir_fd >= 0);
  if (dir_fd < 0) {
    return;
  }
  struct stat anchor_stat;
  CHECK(fstatat(dir_fd, "anchor", &anchor_stat, AT_SYMLINK_NOFOLLOW) == 0);
  faults.fstatat = anchor_stat;
  faults.fstatat.st_ino ^= 1U;
  faults.fstatat_remaining = 1;
  int descriptor = -1;
  CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) ==
        MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor) == MPMC_SHM_OK);
  if (descriptor >= 0) {
    close(descriptor);
  }
  close(dir_fd);
}

static void test_anchor_open_locked_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  char path[MPMC_SHM_PATH_MAX];
  CHECK(join_path(path, sizeof(path), dir, "anchor"));
  mpmc_shm_anchor_info info;
  zero_bytes(&info, sizeof(info));
  check_anchor_open_locked_bad_descriptor(dir, &info);
  check_anchor_open_locked_mode_rejections(dir, &info);
  check_anchor_open_locked_stat_edges(dir, &info);
  check_anchor_open_locked_timeout(dir, &info);
  check_anchor_open_locked_success(dir, &info);
  (void)unlink(path);
  (void)unlink(dir);
}

static void check_anchor_nonce_accepted(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, nonce, sizeof(nonce));
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_OK);
  close(descriptor);
}

static void check_anchor_nonce_zero_rejected(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, nonce, sizeof(nonce));
  uint8_t zeros[MPMC_SHM_NONCE_BYTES] = {0};
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    CHECK(pwrite(descriptor, zeros, sizeof(zeros), 0) ==
          (ssize_t)sizeof(zeros));
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_CORRUPT);
    close(descriptor);
  }
}

static void check_anchor_nonce_open_failure(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, nonce, sizeof(nonce));
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    arm(FAULT_OPEN, EACCES);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    arm(FAULT_PWRITE, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    CHECK(ftruncate(descriptor, 0) == 0);
    close(descriptor);
  }
}

static void check_anchor_nonce_flush_failures(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, nonce, sizeof(nonce));
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    arm(FAULT_FTRUNCATE, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    CHECK(ftruncate(descriptor, 0) == 0);
    arm(FAULT_FSYNC, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    close(descriptor);
  }
}

static void check_anchor_nonce_read_failures(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, nonce, sizeof(nonce));
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    arm_after(FAULT_PREAD, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    CHECK(ftruncate(descriptor, 0) == 0);
    faults.read_zero_remaining = 1;
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_CORRUPT);
    close(descriptor);
  }
}

static void test_anchor_read_nonce_edges(void) {
  check_anchor_nonce_accepted();
  check_anchor_nonce_zero_rejected();
  check_anchor_nonce_open_failure();
  check_anchor_nonce_flush_failures();
  check_anchor_nonce_read_failures();
}

static void check_anchor_resolve_root_edges(mpmc_shm_anchor_info *info) {
  int dir_fd = -1;
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "relative");
  CHECK(mpmc_shm_anchor_resolve(info, &dir_fd) == MPMC_SHM_IO);
  static char long_root[TEST_LONG_ROOT_BYTES];
  long_root[0] = '/';
  fill_bytes('a', long_root + 1, TEST_LONG_ROOT_END - 1);
  long_root[TEST_LONG_ROOT_END] = '\0';
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", long_root);
  CHECK(mpmc_shm_anchor_resolve(info, &dir_fd) == MPMC_SHM_IO);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "/nonexistent-mpmc-parent/child");
  CHECK(mpmc_shm_anchor_resolve(info, &dir_fd) == MPMC_SHM_NOT_FOUND);
}

static void check_anchor_resolve_directory_rejected(mpmc_shm_anchor_info *info,
                                                    const char *dir) {
  char path[MPMC_SHM_PATH_MAX];
  CHECK(join_path(path, sizeof(path), dir, "anchor"));
  CHECK(mkdir(path, TEST_MODE_DIR_PRIVATE) == 0);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", dir);
  int dir_fd = -1;
  CHECK(mpmc_shm_anchor_resolve(info, &dir_fd) == MPMC_SHM_IO);
  CHECK(rmdir(path) == 0);
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  (void)unlink(path);
}

static void check_anchor_resolve_contents(mpmc_shm_anchor_info *info,
                                          const char *dir) {
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", dir);
  uint8_t zeros[MPMC_SHM_NONCE_BYTES] = {0};
  CHECK(write_anchor(dir, zeros, sizeof(zeros)) == 1);
  int dir_fd = -1;
  CHECK(mpmc_shm_anchor_resolve(info, &dir_fd) == MPMC_SHM_CORRUPT);
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_B, nonce, sizeof(nonce));
  CHECK(write_anchor(dir, nonce, sizeof(nonce)) == 1);
  CHECK(mpmc_shm_anchor_resolve(info, &dir_fd) == MPMC_SHM_OK);
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
}

static void test_anchor_resolve_edges(void) {
  mpmc_shm_anchor_info info;
  check_anchor_resolve_root_edges(&info);
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  check_anchor_resolve_directory_rejected(&info, dir);
  check_anchor_resolve_contents(&info, dir);
  (void)unlink(dir);
}

/* Directory mode, device, inode, and path mismatches all invalidate the
 * anchor record. */
static void check_revalidate_anchor_directory(mpmc_shm_anchor_info *info,
                                              const char *dir, int dir_fd) {
  CHECK(chmod(dir, TEST_MODE_DIR_SHARED) == 0);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  CHECK(chmod(dir, TEST_MODE_DIR_PRIVATE) == 0);
  faults.statfs.f_flags = 0;
  faults.statfs_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  flip_device_id(&info->dir_dev);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  flip_device_id(&info->dir_dev);
  info->dir_ino ^= 1U;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  info->dir_ino ^= 1U;
}

static void check_revalidate_anchor_path_stat(mpmc_shm_anchor_info *info,
                                              int dir_fd,
                                              const struct stat *dir_stat) {
  char saved[MPMC_SHM_PATH_MAX];
  copy_bytes(saved, sizeof(saved), info->dir_path);
  char missing[MPMC_SHM_PATH_MAX];
  CHECK(join_path(missing, sizeof(missing), info->dir_path, "missing"));
  CHECK(copy_text(info->dir_path, sizeof(info->dir_path), missing));
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  copy_bytes(info->dir_path, sizeof(saved), saved);
  faults.path_stat = *dir_stat;
  faults.path_stat.st_mode = S_IFDIR | TEST_MODE_DIR_SHARED;
  faults.path_stat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.path_stat = *dir_stat;
  flip_device_id(&faults.path_stat.st_dev);
  faults.path_stat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.path_stat = *dir_stat;
  faults.path_stat.st_ino ^= 1U;
  faults.path_stat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
}

static void
check_revalidate_anchor_anchor_stat(mpmc_shm_anchor_info *info, int dir_fd,
                                    const struct stat *anchor_stat) {
  arm(FAULT_FSTATAT, EIO);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.fstatat = *anchor_stat;
  faults.fstatat.st_mode = S_IFREG | TEST_MODE_FILE_SHARED;
  faults.fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.fstatat = *anchor_stat;
  flip_device_id(&faults.fstatat.st_dev);
  faults.fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.fstatat = *anchor_stat;
  faults.fstatat.st_ino ^= 1U;
  faults.fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  arm(FAULT_OPENAT, EACCES);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  arm_after(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
}

struct anchor_fixture {
  struct stat directory;
  struct stat anchor;
};

static void
check_revalidate_anchor_stat_sequence(mpmc_shm_anchor_info *info, int dir_fd,
                                      const struct anchor_fixture *fixture) {
  faults.stat_sequence[0] = fixture->directory;
  faults.stat_sequence[1] = fixture->anchor;
  faults.stat_sequence[1].st_mode = S_IFREG | TEST_MODE_FILE_SHARED;
  faults.stat_sequence_remaining = 2;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.stat_sequence[0] = fixture->directory;
  faults.stat_sequence[1] = fixture->anchor;
  faults.statfs_skip = 1;
  faults.statfs.f_flags = 0;
  faults.statfs_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.stat_sequence[0] = fixture->directory;
  faults.stat_sequence[1] = fixture->anchor;
  flip_device_id(&faults.stat_sequence[1].st_dev);
  faults.stat_sequence_remaining = 2;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  faults.stat_sequence[0] = fixture->directory;
  faults.stat_sequence[1] = fixture->anchor;
  faults.stat_sequence[1].st_ino ^= 1U;
  faults.stat_sequence_remaining = 2;
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
}

static void check_revalidate_anchor_nonce(mpmc_shm_anchor_info *info,
                                          const char *dir, int dir_fd,
                                          const uint8_t *nonce) {
  arm(FAULT_PREAD, EIO);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  uint8_t other[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_D, other, sizeof(other));
  CHECK(write_anchor(dir, other, sizeof(other)) == 1);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 0);
  CHECK(write_anchor(dir, nonce, MPMC_SHM_NONCE_BYTES) == 1);
  CHECK(mpmc_shm_revalidate_anchor(info, dir_fd) == 1);
}

static void test_revalidate_anchor_edges(void) {
  mpmc_shm_anchor_info info;
  char dir[MPMC_SHM_PATH_MAX];
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_C, nonce, sizeof(nonce));
  int dir_fd = setup_anchor(&info, dir, sizeof(dir), nonce);
  CHECK(dir_fd >= 0);
  if (dir_fd < 0) {
    return;
  }
  char path[MPMC_SHM_PATH_MAX];
  CHECK(join_path(path, sizeof(path), dir, "anchor"));
  struct stat dir_stat;
  struct stat anchor_stat;
  CHECK(fstat(dir_fd, &dir_stat) == 0);
  CHECK(fstatat(dir_fd, "anchor", &anchor_stat, AT_SYMLINK_NOFOLLOW) == 0);

  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 1);
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  check_revalidate_anchor_directory(&info, dir, dir_fd);
  check_revalidate_anchor_path_stat(&info, dir_fd, &dir_stat);
  check_revalidate_anchor_anchor_stat(&info, dir_fd, &anchor_stat);
  struct anchor_fixture fixture = {dir_stat, anchor_stat};
  check_revalidate_anchor_stat_sequence(&info, dir_fd, &fixture);
  check_revalidate_anchor_nonce(&info, dir, dir_fd, nonce);
  close(dir_fd);
  (void)unlink(path);
  (void)unlink(dir);
}

static void check_live_record_roundtrip(const uint8_t *nonce,
                                        live_record_fields fields) {
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 1);
  mpmc_shm_live_record record;
  CHECK(mpmc_shm_read_live_record(descriptor, &record) == 1);
  CHECK(record.state == MPMC_SHM_LIVE_COMMITTED);
  CHECK(record.name_hash == TEST_MARKER_BYTE);
  CHECK(mpmc_shm_read_live_record_ex(descriptor, &record) == 1);
  CHECK(mpmc_shm_read_live_record_reader(descriptor, &record) == 1);
  close(descriptor);
}

static void check_live_record_write_failures(const uint8_t *nonce,
                                             live_record_fields fields) {
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  arm(FAULT_PWRITE, EIO);
  CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 0);
  arm(FAULT_FTRUNCATE, EIO);
  CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 0);
  arm(FAULT_FSYNC, EIO);
  CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 0);
  CHECK(ftruncate(descriptor, 0) == 0);
  close(descriptor);
}

static void check_live_record_reader_failures(const uint8_t *nonce,
                                              live_record_fields fields) {
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  mpmc_shm_live_record record;
  arm(FAULT_FLOCK, EBADF);
  CHECK(mpmc_shm_read_live_record_reader(descriptor, &record) == 0);
  mpmc_shm_live_record seeded;
  mpmc_shm_live_record_set(
      &seeded, nonce,
      (live_record_fields){MPMC_SHM_LIVE_CREATING, TEST_WITNESS_EPOCH});
  faults.pread_bytes = (const uint8_t *)&seeded;
  faults.pread_size = sizeof(seeded);
  faults.pread_remaining = 1;
  CHECK(mpmc_shm_read_live_record_reader(descriptor, &record) == 1);
  close(descriptor);
  (void)fields;
}

static void test_live_record_helpers(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_E, nonce, sizeof(nonce));
  live_record_fields fields = {MPMC_SHM_LIVE_COMMITTED, TEST_MARKER_BYTE};
  check_live_record_roundtrip(nonce, fields);
  mpmc_shm_live_record record;
  CHECK(mpmc_shm_read_live_record(-1, &record) == 0);
  check_live_record_write_failures(nonce, fields);
  check_live_record_reader_failures(nonce, fields);
}

static void check_validate_shm_fd_kind_rejected(void) {
  uint64_t size = 0;
  int pipe_fds[2];
  CHECK(pipe(pipe_fds) == 0);
  CHECK(mpmc_shm_validate_shm_fd(pipe_fds[0], &size) == MPMC_SHM_PERMISSION);
  close(pipe_fds[0]);
  close(pipe_fds[1]);
}

static void check_validate_shm_fd_metadata(int descriptor, uint64_t *size) {
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_uid = geteuid();
  faults.stat.st_nlink = 1;
  faults.stat.st_size = MPMC_SHM_PREFIX_BYTES;
#if defined(__APPLE__)
  faults.stat.st_mode = 0;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, size) == MPMC_SHM_OK);
#endif
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat.st_uid = geteuid() + 1;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, size) == MPMC_SHM_PERMISSION);
  faults.stat.st_uid = geteuid();
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_SHARED;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, size) == MPMC_SHM_PERMISSION);
}

static void check_validate_shm_fd_size_edges(int descriptor, uint64_t *size) {
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat.st_size = -1;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, size) == MPMC_SHM_IO);
  faults.stat.st_size = 0;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, size) == MPMC_SHM_CORRUPT);
  CHECK(mpmc_shm_validate_shm_fd(descriptor, size) == MPMC_SHM_CORRUPT);
  CHECK(ftruncate(descriptor, (off_t)MPMC_SHM_PREFIX_BYTES) == 0);
  CHECK(mpmc_shm_validate_shm_fd(descriptor, size) == MPMC_SHM_OK);
}

static void test_validate_shm_fd_edges(void) {
  uint64_t size = 0;
  check_validate_shm_fd_kind_rejected();
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  check_validate_shm_fd_metadata(descriptor, &size);
  check_validate_shm_fd_size_edges(descriptor, &size);
  close(descriptor);
}

static int create_exclusive_shm(const char *name) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_EXCL
  return shm_open(name, O_RDWR | O_CREAT | O_EXCL, TEST_MODE_FILE_PRIVATE);
}

static void test_open_existing_cloexec_failure(void) {
  char name[TEST_BUFFER_BYTES];
  CHECK(format_unique_name(name, sizeof(name)));
  int descriptor = create_exclusive_shm(name);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(mpmc_shm_open_existing(name) >= 0);
  arm(FAULT_FCNTL, EBADF);
  faults.fcntl_fail_command = F_SETFD;
  CHECK(mpmc_shm_open_existing(name) == -1);
  CHECK(errno == EBADF);
  CHECK(shm_unlink(name) == 0);
}

static void
check_build_names_format_failures(const mpmc_shm_anchor_info *info) {
  mpmc_shm_names names;
  for (int call = 0; call < 4; ++call) {
    arm(FAULT_FORMAT, 0);
    faults.format_skip = call;
    faults.format_result = -1;
    CHECK(mpmc_shm_build_names("name", info, &names) == MPMC_SHM_IO);
    arm(FAULT_FORMAT, 0);
    faults.format_skip = call;
    faults.format_result = INT_MAX;
    CHECK(mpmc_shm_build_names("name", info, &names) == MPMC_SHM_IO);
  }
}

static void test_format_failure_edges(void) {
  mpmc_shm_anchor_info info;
  zero_bytes(&info, sizeof(info));
  CHECK(copy_text(info.anchor_path, sizeof(info.anchor_path),
                  "/tmp/mpmc-anchor"));
  check_build_names_format_failures(&info);
  char dir[MPMC_SHM_PATH_MAX];
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  arm(FAULT_FORMAT, 0);
  faults.format_skip = 0;
  faults.format_result = -1;
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_IO);
  test_env_set("TEST_TMPDIR", "/tmp/x");
  char out[TEST_BUFFER_BYTES];
  arm(FAULT_FORMAT, 0);
  faults.format_skip = 0;
  faults.format_result = -1;
  CHECK(mpmc_shm_test_anchor_root(out, sizeof(out)) == -1);
  // A genuinely short buffer drives the truncation arm without injection.
  char small[TEST_SMALL_BUFFER_BYTES];
  CHECK(mpmc_shm_test_anchor_root(small, sizeof(small)) == -1);
  test_env_unset("TEST_TMPDIR");
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "/tmp/mpmc-anchor-format");
  int dir_fd = -1;
  arm(FAULT_FORMAT, 0);
  faults.format_skip = 0;
  faults.format_result = -1;
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_IO);
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
}

static void test_path_helpers(void) {
  char buffer[TEST_BUFFER_BYTES];
  CHECK(copy_text(buffer, sizeof(buffer), "anchor"));
  CHECK(strcmp(buffer, "anchor") == 0);
  CHECK(!copy_text(buffer, 4U, "anchor"));
  CHECK(join_path(buffer, sizeof(buffer), "/tmp/root", "file"));
  CHECK(strcmp(buffer, "/tmp/root/file") == 0);
  CHECK(!join_path(buffer, 8U, "/tmp/root", "file"));
  char tiny[TEST_SMALL_BUFFER_BYTES];
  CHECK(make_temp_dir(tiny, sizeof(tiny)) == 0);
}

/* ------------------------------------------------------------------------- */
/* Create, reclaim, and attach                                               */
/* ------------------------------------------------------------------------- */

/* Fill a valid prefix for name with the given nonces and layout. */
/* ------------------------------------------------------------------------- */
/* Close, remove, and recover paths                                          */
/* ------------------------------------------------------------------------- */
/* Fault-injection cases arrange one fixture, perform exactly one injected
 * operation, and assert the outcome.  Fixture helpers assert their setup so a
 * broken fixture cannot masquerade as the behavior under test; the fault
 * tables are data, not exercised behavior. */

enum close_fixture_literal {
  TEST_CLOSE_SLOTS = 2,
  TEST_CLOSE_SLOT_SIZE = 64,
};

typedef struct close_fixture {
  char name[TEST_BUFFER_BYTES];
  char dir[MPMC_SHM_PATH_MAX];
  char lock_name[MPMC_SHM_NAME_SIDECAR_BYTES];
  char live_name[MPMC_SHM_NAME_SIDECAR_BYTES];
  mpmc_shm_config config;
  mpmc_shm *channel;
} close_fixture;

static void open_close_fixture(close_fixture *fixture, const char *suffix) {
  zero_bytes(fixture, sizeof(*fixture));
  fixture->config.size = (uint32_t)sizeof(fixture->config);
  fixture->config.peers = MPMC_SHM_PEERS_SAME_UID;
  fixture->config.slots = TEST_CLOSE_SLOTS;
  fixture->config.slot_size = TEST_CLOSE_SLOT_SIZE;
  mpmc_test_format(fixture->name, sizeof(fixture->name), "shm-internals-%ld-%s",
                   (long)getpid(), suffix);
  CHECK(make_temp_dir(fixture->dir, sizeof(fixture->dir)) == 1);
  if (fixture->dir[0] == '\0') {
    return;
  }
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", fixture->dir);
  mpmc_shm_status error = MPMC_SHM_OK;
  fixture->channel = mpmc_shm_connect(fixture->name, &fixture->config, &error);
  CHECK(fixture->channel != NULL);
  if (fixture->channel == NULL) {
    return;
  }
  char dir_out[MPMC_SHM_PATH_MAX];
  char lock_out[MPMC_SHM_NAME_SIDECAR_BYTES];
  char live_out[MPMC_SHM_NAME_SIDECAR_BYTES];
  CHECK(mpmc_shm_test_sidecar_paths(fixture->channel, dir_out, sizeof(dir_out),
                                    lock_out, sizeof(lock_out), live_out,
                                    sizeof(live_out)) == MPMC_SHM_OK);
  CHECK(copy_text(fixture->lock_name, sizeof(fixture->lock_name), lock_out));
  CHECK(copy_text(fixture->live_name, sizeof(fixture->live_name), live_out));
}

static void unlink_fixture_sidecar(const char *dir, const char *name) {
  char path[MPMC_SHM_PATH_MAX];
  if (join_path(path, sizeof(path), dir, name)) {
    (void)unlink(path);
  }
}

/* Release the handle without last-close cleanup, then remove every persistent
 * artifact this fixture created.  Tests that exercise the public close path
 * set channel to NULL themselves. */
static void close_fixture_destroy(close_fixture *fixture) {
  if (fixture->channel != NULL) {
    mpmc_shm_handle_release(fixture->channel);
    fixture->channel = NULL;
  }
  char internal[MPMC_SHM_NAME_SHM_BYTES];
  if (fixture->name[0] != '\0' &&
      mpmc_shm_test_internal_name(fixture->name, internal, sizeof(internal)) ==
          MPMC_SHM_OK) {
    (void)shm_unlink(internal);
  }
  unlink_fixture_sidecar(fixture->dir, "anchor");
  if (fixture->lock_name[0] != '\0') {
    unlink_fixture_sidecar(fixture->dir, fixture->lock_name);
  }
  if (fixture->live_name[0] != '\0') {
    unlink_fixture_sidecar(fixture->dir, fixture->live_name);
  }
  if (fixture->dir[0] != '\0') {
    (void)rmdir(fixture->dir);
  }
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
}

static void test_close_last_object(void) {
  reset_faults();
  close_fixture fixture;
  open_close_fixture(&fixture, "close-success");
  if (fixture.channel != NULL) {
    mpmc_shm_close(fixture.channel);
    fixture.channel = NULL;
    mpmc_shm_status error = MPMC_SHM_OK;
    CHECK(mpmc_shm_remove(fixture.name, &error) == MPMC_SHM_NOT_FOUND);
    CHECK(error == MPMC_SHM_NOT_FOUND);
  }
  close_fixture_destroy(&fixture);
}

static void test_close_invalid_handles(void) {
  reset_faults();
  mpmc_shm_close(NULL);
  mpmc_shm fake;
  zero_bytes(&fake, sizeof(fake));
  fake.magic = 1U;
  mpmc_shm_close(&fake);
  fake.magic = MPMC_SHM_HANDLE_MAGIC + 1U;
  mpmc_shm_close(&fake);
  close_fixture fixture;
  open_close_fixture(&fixture, "close-stale");
  if (fixture.channel != NULL) {
    fixture.channel->epoch += 1;
    mpmc_shm_close(fixture.channel);
    fixture.channel = NULL;
  }
  close_fixture_destroy(&fixture);
}

static void run_close_dir_failure(const char *suffix, int which) {
  close_fixture fixture;
  open_close_fixture(&fixture, suffix);
  if (fixture.channel != NULL) {
    if (which == 0) {
      arm(FAULT_OPEN, EACCES);
    } else if (which == 1) {
      arm(FAULT_FSTAT, EIO);
    } else if (which == 2) {
      CHECK(chmod(fixture.dir, (mode_t)TEST_MODE_DIR_SHARED) == 0);
    } else if (which == 3) {
      flip_device_id(&fixture.channel->dir_dev);
    } else {
      fixture.channel->dir_ino ^= 1U;
    }
    mpmc_shm_close(fixture.channel);
    fixture.channel = NULL;
    if (which == 2) {
      CHECK(chmod(fixture.dir, (mode_t)TEST_MODE_DIR_PRIVATE) == 0);
    }
  }
  close_fixture_destroy(&fixture);
}

static void test_close_open_dir_edges(void) {
  reset_faults();
  run_close_dir_failure("close-dir-open", 0);
  run_close_dir_failure("close-dir-stat", 1);
  run_close_dir_failure("close-dir-mode", 2);
  run_close_dir_failure("close-dir-device", 3);
  run_close_dir_failure("close-dir-inode", 4);
}

static void run_close_lock_failure(const char *suffix, int which) {
  close_fixture fixture;
  open_close_fixture(&fixture, suffix);
  if (fixture.channel == NULL) {
    close_fixture_destroy(&fixture);
    return;
  }
  int holder = -1;
  if (which == 0) {
    arm(FAULT_OPENAT, EACCES);
  } else if (which == 1) {
    holder = open_private_file(fixture.dir, fixture.lock_name,
                               TEST_MODE_FILE_PRIVATE);
    CHECK(holder >= 0);
    if (holder >= 0) {
      CHECK(flock(holder, LOCK_EX) == 0);
    }
  } else if (which == 2) {
    unlink_fixture_sidecar(fixture.dir, "anchor");
  } else {
    faults.skip[FAULT_FSTATFS] = 3;
    faults.remaining[FAULT_FSTATFS] = 1;
    faults.error[FAULT_FSTATFS] = EIO;
  }
  mpmc_shm_close(fixture.channel);
  fixture.channel = NULL;
  if (holder >= 0) {
    CHECK(flock(holder, LOCK_UN) == 0);
    close(holder);
  }
  close_fixture_destroy(&fixture);
}

static void test_close_open_lock_edges(void) {
  reset_faults();
  run_close_lock_failure("close-lock-open", 0);
  run_close_lock_failure("close-lock-timeout", 1);
  run_close_lock_failure("close-lock-anchor", 2);
  run_close_lock_failure("close-lock-sidecar", 3);
}

typedef struct live_identity_fixture {
  close_fixture fixture;
  int dir_fd;
  int live_fd;
} live_identity_fixture;

static int open_live_identity_fixture(live_identity_fixture *state,
                                      const char *suffix) {
  state->dir_fd = -1;
  state->live_fd = -1;
  open_close_fixture(&state->fixture, suffix);
  if (state->fixture.channel == NULL) {
    return 0;
  }
  state->dir_fd = open_anchor_directory(state->fixture.dir);
  if (state->dir_fd < 0) {
    return 0;
  }
  char live_path[MPMC_SHM_PATH_MAX] = {0};
  if (!join_path(live_path, sizeof(live_path), state->fixture.dir,
                 state->fixture.live_name)) {
    return 0;
  }
  state->live_fd = open(live_path, O_RDWR | O_CLOEXEC);
  return state->live_fd >= 0;
}

static void destroy_live_identity_fixture(live_identity_fixture *state) {
  if (state->live_fd >= 0) {
    close(state->live_fd);
  }
  if (state->dir_fd >= 0) {
    close(state->dir_fd);
  }
  close_fixture_destroy(&state->fixture);
}

static void check_live_identity_device_and_inode(live_identity_fixture *state) {
  mpmc_shm *channel = state->fixture.channel;
  CHECK(mpmc_shm_close_live_identity(channel, state->dir_fd, state->live_fd) ==
        1);
  flip_device_id(&channel->live_dev);
  CHECK(mpmc_shm_close_live_identity(channel, state->dir_fd, state->live_fd) ==
        0);
  flip_device_id(&channel->live_dev);
  channel->live_ino ^= 1U;
  CHECK(mpmc_shm_close_live_identity(channel, state->dir_fd, state->live_fd) ==
        0);
  channel->live_ino ^= 1U;
}

static void check_live_identity_fstat_fault(live_identity_fixture *state) {
  arm_after(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_close_live_identity(state->fixture.channel, state->dir_fd,
                                     state->live_fd) == 0);
}

static void check_live_identity_revalidation(live_identity_fixture *state) {
  unlink_fixture_sidecar(state->fixture.dir, state->fixture.live_name);
  CHECK(mpmc_shm_close_live_identity(state->fixture.channel, state->dir_fd,
                                     state->live_fd) == 0);
}

static void test_close_live_identity_edges(void) {
  reset_faults();
  live_identity_fixture state;
  if (!open_live_identity_fixture(&state, "close-live")) {
    destroy_live_identity_fixture(&state);
    return;
  }
  check_live_identity_device_and_inode(&state);
  check_live_identity_fstat_fault(&state);
  check_live_identity_revalidation(&state);
  destroy_live_identity_fixture(&state);
}

static void test_close_read_object_name_edges(void) {
  reset_faults();
  close_fixture fixture;
  open_close_fixture(&fixture, "close-read-name");
  if (fixture.channel == NULL) {
    close_fixture_destroy(&fixture);
    return;
  }
  char object_name[MPMC_SHM_NAME_MAX + 1];
  CHECK(mpmc_shm_close_read_object_name(
            fixture.channel, fixture.channel->live_fd, object_name) == 1);
  CHECK(strcmp(object_name, fixture.name) == 0);
  fixture.channel->live_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_read_object_name(
            fixture.channel, fixture.channel->live_fd, object_name) == 0);
  fixture.channel->live_nonce[0] ^= (uint8_t)1;
  mpmc_shm_test_corrupt_prefix(fixture.channel);
  CHECK(mpmc_shm_close_read_object_name(
            fixture.channel, fixture.channel->live_fd, object_name) == 0);
  mpmc_shm_prefix *prefix = (mpmc_shm_prefix *)fixture.channel->base;
  __atomic_store_n(&prefix->magic, MPMC_SHM_PREFIX_MAGIC, __ATOMIC_RELEASE);
  CHECK(mpmc_shm_close_read_object_name(
            fixture.channel, fixture.channel->live_fd, object_name) == 1);
  fixture.channel->anchor_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_read_object_name(
            fixture.channel, fixture.channel->live_fd, object_name) == 0);
  fixture.channel->anchor_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_read_object_name(
            fixture.channel, fixture.channel->live_fd, object_name) == 1);
  close_fixture_destroy(&fixture);
}

static void check_mapping_handle_mismatches(close_fixture *fixture,
                                            const char *object_name) {
  fixture->channel->anchor_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->anchor_nonce[0] ^= (uint8_t)1;
  fixture->channel->generation[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->generation[0] ^= (uint8_t)1;
  fixture->channel->live_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->live_nonce[0] ^= (uint8_t)1;
}

static void check_mapping_header_mismatches(close_fixture *fixture,
                                            const char *object_name) {
  __atomic_store_n(&fixture->channel->header->magic, 0, __ATOMIC_RELEASE);
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  __atomic_store_n(&fixture->channel->header->magic, MPMC_SHM_MAGIC,
                   __ATOMIC_RELEASE);
  fixture->channel->header->name[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->header->name[0] ^= (uint8_t)1;
  fixture->channel->header->generation[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->header->generation[0] ^= (uint8_t)1;
}

static void check_mapping_header_nonce_mismatches(close_fixture *fixture,
                                                  const char *object_name) {
  fixture->channel->header->anchor_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->header->anchor_nonce[0] ^= (uint8_t)1;
  fixture->channel->header->live_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->header->live_nonce[0] ^= (uint8_t)1;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 1);
}

static void check_object_field_mismatches(close_fixture *fixture,
                                          const char *object_name) {
  flip_device_id(&fixture->channel->shm_dev);
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  flip_device_id(&fixture->channel->shm_dev);
  fixture->channel->shm_ino ^= 1U;
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  fixture->channel->shm_ino ^= 1U;
}

static void inject_object_stat_size(off_t size) {
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat.st_uid = geteuid();
  faults.stat.st_size = size;
  faults.stat_remaining = 1;
}

static void check_object_fstat_and_size_faults(close_fixture *fixture,
                                               const char *object_name) {
  arm_after(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  inject_object_stat_size((off_t)TEST_SHM_SHORT_BYTES);
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  inject_object_stat_size((off_t)TEST_SHM_HEADER_ONLY_BYTES);
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  faults.stat_remaining = 0;
}

static void check_object_mapping_faults(close_fixture *fixture,
                                        const char *object_name) {
  arm(FAULT_MMAP, ENOMEM);
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
  check_mapping_handle_mismatches(fixture, object_name);
  check_mapping_header_mismatches(fixture, object_name);
  check_mapping_header_nonce_mismatches(fixture, object_name);
  mpmc_shm_test_corrupt_prefix(fixture->channel);
  CHECK(mpmc_shm_close_object_matches(fixture->channel, object_name) == 0);
}

static void test_close_object_matches_edges(void) {
  reset_faults();
  close_fixture fixture;
  open_close_fixture(&fixture, "close-object");
  if (fixture.channel != NULL) {
    char object_name[MPMC_SHM_NAME_MAX + 1];
    CHECK(mpmc_shm_close_read_object_name(
              fixture.channel, fixture.channel->live_fd, object_name) == 1);
    CHECK(mpmc_shm_close_object_matches(fixture.channel, object_name) == 1);
    check_object_field_mismatches(&fixture, object_name);
    check_object_fstat_and_size_faults(&fixture, object_name);
    check_object_mapping_faults(&fixture, object_name);
  }
  close_fixture_destroy(&fixture);
}

static void install_size_probe_object(const char *internal, uint64_t size) {
  CHECK(shm_unlink(internal) == 0);
  int descriptor = create_exclusive_shm(internal);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    CHECK(ftruncate(descriptor, (off_t)size) == 0);
    close(descriptor);
  }
}

static void run_close_object_size(const char *suffix, uint64_t size) {
  close_fixture fixture;
  open_close_fixture(&fixture, suffix);
  if (fixture.channel == NULL) {
    close_fixture_destroy(&fixture);
    return;
  }
  char internal[MPMC_SHM_NAME_SHM_BYTES];
  CHECK(mpmc_shm_test_internal_name(fixture.name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  if (size == 0) {
    CHECK(shm_unlink(internal) == 0);
  } else {
    install_size_probe_object(internal, size);
  }
  char object_name[MPMC_SHM_NAME_MAX + 1];
  CHECK(copy_text(object_name, sizeof(object_name), fixture.name));
  CHECK(mpmc_shm_close_object_matches(fixture.channel, object_name) == 0);
  close_fixture_destroy(&fixture);
}

static void test_close_object_missing_sizes(void) {
  reset_faults();
  run_close_object_size("close-object-absent", 0);
  run_close_object_size("close-object-short", TEST_SHM_SHORT_BYTES);
  run_close_object_size("close-object-nosize", TEST_SHM_HEADER_ONLY_BYTES);
}

typedef struct last_object_fixture {
  close_fixture fixture;
  int dir_fd;
  int live_fd;
} last_object_fixture;

static int open_last_object_fixture(last_object_fixture *state,
                                    const char *suffix) {
  state->dir_fd = -1;
  state->live_fd = -1;
  open_close_fixture(&state->fixture, suffix);
  if (state->fixture.channel == NULL) {
    return 0;
  }
  state->dir_fd = open_anchor_directory(state->fixture.dir);
  if (state->dir_fd < 0) {
    return 0;
  }
  state->live_fd =
      mpmc_shm_open_sidecar(state->dir_fd, state->fixture.live_name);
  return state->live_fd >= 0;
}

static void destroy_last_object_fixture(last_object_fixture *state) {
  if (state->live_fd >= 0) {
    close(state->live_fd);
  }
  if (state->dir_fd >= 0) {
    close(state->dir_fd);
  }
  close_fixture_destroy(&state->fixture);
}

static void check_last_object_identity_skip(last_object_fixture *state) {
  state->fixture.channel->live_ino ^= 1U;
  mpmc_shm_close_last_object(state->fixture.channel, state->dir_fd,
                             state->live_fd);
  state->fixture.channel->live_ino ^= 1U;
}

static void check_last_object_fstat_skip(last_object_fixture *state) {
  if (state->fixture.channel->live_fd >= 0) {
    close(state->fixture.channel->live_fd);
    state->fixture.channel->live_fd = -1;
  }
  faults.skip[FAULT_FSTAT] = 3;
  faults.remaining[FAULT_FSTAT] = 1;
  faults.error[FAULT_FSTAT] = EIO;
  mpmc_shm_close_last_object(state->fixture.channel, state->dir_fd,
                             state->live_fd);
}

static void check_last_object_shm_skip(last_object_fixture *state) {
  state->fixture.channel->shm_ino ^= 1U;
  mpmc_shm_close_last_object(state->fixture.channel, state->dir_fd,
                             state->live_fd);
  state->fixture.channel->shm_ino ^= 1U;
  mpmc_shm_close_last_object(state->fixture.channel, state->dir_fd,
                             state->live_fd);
}

static void test_close_last_object_edges(void) {
  reset_faults();
  last_object_fixture state;
  if (!open_last_object_fixture(&state, "close-last-edges")) {
    destroy_last_object_fixture(&state);
    return;
  }
  check_last_object_identity_skip(&state);
  check_last_object_fstat_skip(&state);
  check_last_object_shm_skip(&state);
  destroy_last_object_fixture(&state);
}

typedef struct last_attempt_fixture {
  close_fixture fixture;
  char saved_dir[MPMC_SHM_PATH_MAX];
  char saved_lock[MPMC_SHM_NAME_SIDECAR_BYTES];
  char saved_live[MPMC_SHM_NAME_SIDECAR_BYTES];
} last_attempt_fixture;

static int open_last_attempt_fixture(last_attempt_fixture *state,
                                     const char *suffix) {
  open_close_fixture(&state->fixture, suffix);
  if (state->fixture.channel == NULL) {
    return 0;
  }
  CHECK(copy_text(state->saved_dir, sizeof(state->saved_dir),
                  state->fixture.channel->dir_path));
  CHECK(copy_text(state->saved_lock, sizeof(state->saved_lock),
                  state->fixture.channel->lock_name));
  CHECK(copy_text(state->saved_live, sizeof(state->saved_live),
                  state->fixture.channel->live_name));
  return 1;
}

static void check_attempt_bad_dir(last_attempt_fixture *state) {
  CHECK(copy_text(state->fixture.channel->dir_path,
                  sizeof(state->fixture.channel->dir_path),
                  "/nonexistent-mpmc-close-dir"));
  mpmc_shm_last_close_attempt(state->fixture.channel);
  CHECK(copy_text(state->fixture.channel->dir_path,
                  sizeof(state->fixture.channel->dir_path), state->saved_dir));
}

static void check_attempt_bad_lock(last_attempt_fixture *state) {
  CHECK(copy_text(state->fixture.channel->lock_name,
                  sizeof(state->fixture.channel->lock_name), "missing/child"));
  mpmc_shm_last_close_attempt(state->fixture.channel);
  CHECK(copy_text(state->fixture.channel->lock_name,
                  sizeof(state->fixture.channel->lock_name),
                  state->saved_lock));
}

static void check_attempt_bad_live(last_attempt_fixture *state) {
  CHECK(copy_text(state->fixture.channel->live_name,
                  sizeof(state->fixture.channel->live_name), "missing/child"));
  mpmc_shm_last_close_attempt(state->fixture.channel);
  CHECK(copy_text(state->fixture.channel->live_name,
                  sizeof(state->fixture.channel->live_name),
                  state->saved_live));
}

static void check_attempt_missing_live_fd(last_attempt_fixture *state) {
  mpmc_shm_last_close_attempt(state->fixture.channel);
}

static void test_last_close_attempt_edges(void) {
  reset_faults();
  last_attempt_fixture state;
  if (!open_last_attempt_fixture(&state, "close-attempt")) {
    close_fixture_destroy(&state.fixture);
    return;
  }
  check_attempt_bad_dir(&state);
  check_attempt_bad_lock(&state);
  check_attempt_bad_live(&state);
  check_attempt_missing_live_fd(&state);
  /* The attempt helper closes only descriptors; destroy releases the handle. */
  close_fixture_destroy(&state.fixture);
}

/* ---- remove: public entry points, revalidation, validation, and act ---- */

enum remove_literal {
  TEST_SHM_MAP_BYTES = 4096,
  TEST_RECORD_HASH = 0x1234,
  TEST_SKIP_OPENAT_LIVE = 4,
  TEST_SKIP_FSTATFS_LIVE = 9,
  TEST_DEAD_MAGIC = 0xdead,
};

typedef struct remove_setup {
  char name[TEST_BUFFER_BYTES];
  char dir[MPMC_SHM_PATH_MAX];
  mpmc_shm_anchor_info anchor;
  mpmc_shm_names names;
  mpmc_shm_layout layout;
  int dir_fd;
  int lock_fd;
  int live_fd;
  int shm_fd;
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  uint8_t *map;
} remove_setup;

static int reset_named_shm(const char *name, uint64_t bytes) {
  (void)shm_unlink(name);
  int descriptor = create_exclusive_shm(name);
  if (descriptor < 0) {
    return -1;
  }
  if (ftruncate(descriptor, (off_t)bytes) != 0) {
    close(descriptor);
    (void)shm_unlink(name);
    return -1;
  }
  close(descriptor);
  return 0;
}

static int open_remove_setup(remove_setup *setup, const char *suffix) {
  zero_bytes(setup, sizeof(*setup));
  setup->dir_fd = -1;
  setup->lock_fd = -1;
  setup->live_fd = -1;
  setup->shm_fd = -1;
  mpmc_test_format(setup->name, sizeof(setup->name), "shm-internals-%ld-%s",
                   (long)getpid(), suffix);
  if (!make_temp_dir(setup->dir, sizeof(setup->dir))) {
    return 0;
  }
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", setup->dir);
  if ((mpmc_shm_status)mpmc_shm_anchor_resolve(&setup->anchor,
                                               &setup->dir_fd) != MPMC_SHM_OK) {
    return 0;
  }
  if (mpmc_shm_build_names(setup->name, &setup->anchor, &setup->names) !=
      MPMC_SHM_OK) {
    return 0;
  }
  if (mpmc_shm_compute_layout(TEST_CLOSE_SLOTS, TEST_CLOSE_SLOT_SIZE,
                              &setup->layout) != MPMC_SHM_OK) {
    return 0;
  }
  setup->lock_fd = mpmc_shm_open_sidecar(setup->dir_fd, setup->names.lock);
  setup->live_fd = mpmc_shm_open_sidecar(setup->dir_fd, setup->names.live);
  if (setup->lock_fd < 0 || setup->live_fd < 0) {
    return 0;
  }
  if (reset_named_shm(setup->names.shm, setup->layout.total_bytes) != 0) {
    return 0;
  }
  setup->shm_fd = mpmc_shm_open_existing(setup->names.shm);
  return setup->shm_fd >= 0;
}

static void close_remove_setup(remove_setup *setup) {
  if (setup->map != NULL) {
    free(setup->map);
    setup->map = NULL;
  }
  if (setup->shm_fd >= 0) {
    close(setup->shm_fd);
  }
  if (setup->live_fd >= 0) {
    close(setup->live_fd);
  }
  if (setup->lock_fd >= 0) {
    (void)flock(setup->lock_fd, LOCK_UN);
    close(setup->lock_fd);
  }
  if (setup->dir_fd >= 0) {
    close(setup->dir_fd);
  }
  (void)shm_unlink(setup->names.shm);
  unlink_fixture_sidecar(setup->dir, setup->names.lock);
  unlink_fixture_sidecar(setup->dir, setup->names.live);
  unlink_fixture_sidecar(setup->dir, "anchor");
  if (setup->dir[0] != '\0') {
    (void)rmdir(setup->dir);
  }
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
}

static void refresh_remove_object(remove_setup *setup) {
  if (setup->shm_fd >= 0) {
    close(setup->shm_fd);
  }
  setup->shm_fd = -1;
  if (reset_named_shm(setup->names.shm, setup->layout.total_bytes) != 0) {
    return;
  }
  setup->shm_fd = mpmc_shm_open_existing(setup->names.shm);
}

static void check_header_removed(const char *internal) {
  int descriptor = mpmc_shm_open_existing(internal);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  void *header_map =
      mmap(NULL, MPMC_SHM_HEADER_BYTES, PROT_READ, MAP_SHARED, descriptor, 0);
  CHECK(header_map != MAP_FAILED);
  if (header_map != MAP_FAILED) {
    const mpmc_shm_header *header =
        (const mpmc_shm_header *)((const uint8_t *)header_map +
                                  MPMC_SHM_HEADER_OFFSET);
    CHECK(__atomic_load_n(&header->removed, __ATOMIC_ACQUIRE) != 0U);
    (void)munmap(header_map, MPMC_SHM_HEADER_BYTES);
  }
  close(descriptor);
}

static void run_remove_size_case(const char *suffix, uint64_t bytes) {
  remove_setup setup;
  CHECK(open_remove_setup(&setup, suffix));
  if (setup.shm_fd < 0) {
    close_remove_setup(&setup);
    return;
  }
  /* macOS rounds POSIX shm objects to whole pages, so a real short object
   * cannot be created there.  Inject the size into the one fstat that
   * validate_shm_fd performs; the object itself stays real and openable. */
  int shm_fd = -1;
  uint64_t size = 0;
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat.st_uid = geteuid();
  faults.stat.st_size = (off_t)bytes;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_remove_open_shm(setup.names.shm, &shm_fd, &size) ==
        MPMC_SHM_CORRUPT);
  CHECK(shm_fd == -1);
  close_remove_setup(&setup);
}

static void check_named_object_absent(const char *name) {
  int present = mpmc_shm_open_existing(name);
  CHECK(present < 0);
  if (present >= 0) {
    close(present);
  }
}

static void remove_without_holder_attempt(close_fixture *fixture,
                                          char *internal,
                                          mpmc_shm_status *error) {
  CHECK(mpmc_shm_test_internal_name(fixture->name, internal,
                                    MPMC_SHM_NAME_SHM_BYTES) == MPMC_SHM_OK);
  CHECK(close(fixture->channel->live_fd) == 0);
  fixture->channel->live_fd = -1;
  CHECK(mpmc_shm_remove(fixture->name, error) == MPMC_SHM_OK);
  CHECK(*error == MPMC_SHM_OK);
}

static void check_remove_without_holder(void) {
  close_fixture fixture;
  char internal[MPMC_SHM_NAME_SHM_BYTES];
  mpmc_shm_status error = MPMC_SHM_OK;
  open_close_fixture(&fixture, "remove-noholder");
  if (fixture.channel != NULL) {
    remove_without_holder_attempt(&fixture, internal, &error);
    check_named_object_absent(internal);
  }
  close_fixture_destroy(&fixture);
}

static void finish_holder_removal(close_fixture *fixture,
                                  const char *internal) {
  mpmc_shm_status error = MPMC_SHM_OK;
  check_header_removed(internal);
  mpmc_shm_close(fixture->channel);
  fixture->channel = NULL;
  CHECK(mpmc_shm_remove(fixture->name, &error) == MPMC_SHM_NOT_FOUND);
  CHECK(error == MPMC_SHM_NOT_FOUND);
}

static void check_remove_with_holder(void) {
  close_fixture fixture;
  char internal[MPMC_SHM_NAME_SHM_BYTES];
  mpmc_shm_status error = MPMC_SHM_OK;
  open_close_fixture(&fixture, "remove-holder");
  if (fixture.channel != NULL) {
    CHECK(mpmc_shm_test_internal_name(fixture.name, internal,
                                      sizeof(internal)) == MPMC_SHM_OK);
    CHECK(mpmc_shm_remove(fixture.name, &error) == MPMC_SHM_OK);
    CHECK(error == MPMC_SHM_OK);
    finish_holder_removal(&fixture, internal);
  }
  close_fixture_destroy(&fixture);
}

static void check_remove_fault_cases(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  open_close_fixture(&fixture, "remove-faults");
  if (fixture.channel != NULL) {
    arm(FAULT_SHM_OPEN, EACCES);
    CHECK(mpmc_shm_remove(fixture.name, &error) == MPMC_SHM_PERMISSION);
    CHECK(error == MPMC_SHM_PERMISSION);
    arm(FAULT_MMAP, ENOMEM);
    CHECK(mpmc_shm_remove(fixture.name, &error) == MPMC_SHM_IO);
    CHECK(error == MPMC_SHM_IO);
  }
  close_fixture_destroy(&fixture);
}

static void test_remove_public_paths(void) {
  reset_faults();
  check_remove_without_holder();
  check_remove_with_holder();
  check_remove_fault_cases();
  run_remove_size_case("remove-short", TEST_SHM_SHORT_BYTES);
  run_remove_size_case("remove-header-only", TEST_SHM_HEADER_ONLY_BYTES);
}

static remove_fds remove_setup_fds(const remove_setup *setup) {
  remove_fds fds = {setup->shm_fd, setup->live_fd, setup->lock_fd,
                    setup->dir_fd};
  return fds;
}

static void check_revalidate_anchor(remove_setup *setup) {
  remove_fds fds = remove_setup_fds(setup);
  setup->anchor.dir_ino ^= 1U;
  CHECK(mpmc_shm_remove_revalidate(&setup->anchor, fds, &setup->names) == 0);
  setup->anchor.dir_ino ^= 1U;
  CHECK(mpmc_shm_remove_revalidate(&setup->anchor, fds, &setup->names) == 1);
}

static void check_revalidate_lock_sidecar(remove_setup *setup) {
  unlink_fixture_sidecar(setup->dir, setup->names.lock);
  remove_fds fds = remove_setup_fds(setup);
  CHECK(mpmc_shm_remove_revalidate(&setup->anchor, fds, &setup->names) == 0);
  close(setup->lock_fd);
  setup->lock_fd = mpmc_shm_open_sidecar(setup->dir_fd, setup->names.lock);
  CHECK(setup->lock_fd >= 0);
  fds = remove_setup_fds(setup);
  CHECK(mpmc_shm_remove_revalidate(&setup->anchor, fds, &setup->names) == 1);
}

static void check_revalidate_live_sidecar(remove_setup *setup) {
  unlink_fixture_sidecar(setup->dir, setup->names.live);
  remove_fds fds = remove_setup_fds(setup);
  CHECK(mpmc_shm_remove_revalidate(&setup->anchor, fds, &setup->names) == 0);
  close(setup->live_fd);
  setup->live_fd = mpmc_shm_open_sidecar(setup->dir_fd, setup->names.live);
  CHECK(setup->live_fd >= 0);
  fds = remove_setup_fds(setup);
  CHECK(mpmc_shm_remove_revalidate(&setup->anchor, fds, &setup->names) == 1);
}

static void check_revalidate_shm_object(remove_setup *setup) {
  (void)shm_unlink(setup->names.shm);
  remove_fds fds = remove_setup_fds(setup);
  CHECK(mpmc_shm_remove_revalidate(&setup->anchor, fds, &setup->names) == 0);
}

static void test_remove_revalidate_edges(void) {
  reset_faults();
  remove_setup setup;
  CHECK(open_remove_setup(&setup, "remove-revalidate"));
  if (setup.shm_fd < 0) {
    close_remove_setup(&setup);
    return;
  }
  remove_fds fds = remove_setup_fds(&setup);
  CHECK(mpmc_shm_remove_revalidate(&setup.anchor, fds, &setup.names) == 1);
  check_revalidate_anchor(&setup);
  check_revalidate_lock_sidecar(&setup);
  check_revalidate_live_sidecar(&setup);
  check_revalidate_shm_object(&setup);
  close_remove_setup(&setup);
}

typedef struct validate_fixture {
  remove_setup setup;
  sidecar_fds live;
  remove_flags flags;
  mpmc_shm_nonce expected;
  mpmc_shm_header *header;
} validate_fixture;

static int open_validate_fixture(validate_fixture *state, const char *suffix) {
  CHECK(open_remove_setup(&state->setup, suffix));
  if (state->setup.shm_fd < 0) {
    close_remove_setup(&state->setup);
    return 0;
  }
  remove_setup *setup = &state->setup;
  fill_bytes(TEST_PATTERN_A, setup->live_nonce, sizeof(setup->live_nonce));
  fill_bytes(TEST_PATTERN_B, setup->generation, sizeof(setup->generation));
  CHECK(mpmc_shm_write_live_record(
            setup->live_fd, setup->live_nonce,
            (live_record_fields){MPMC_SHM_LIVE_CREATING,
                                 setup->names.public_hash}) == 1);
  setup->map = calloc(1, (size_t)setup->layout.total_bytes);
  CHECK(setup->map != NULL);
  if (setup->map == NULL) {
    close_remove_setup(setup);
    return 0;
  }
  mpmc_shm_write_prefix((mpmc_shm_prefix *)setup->map, setup->name,
                        setup->anchor.nonce, setup->live_nonce,
                        setup->generation, &setup->layout);
  state->header = (mpmc_shm_header *)(setup->map + MPMC_SHM_HEADER_OFFSET);
  mpmc_shm_write_header(state->header, setup->name, setup->anchor.nonce,
                        setup->live_nonce, setup->generation, &setup->layout);
  __atomic_store_n(&state->header->magic, MPMC_SHM_MAGIC, __ATOMIC_RELEASE);
  state->live.fd = setup->live_fd;
  state->live.dir_fd = setup->dir_fd;
  state->flags = (remove_flags){0, 0};
  copy_bytes(&state->expected, sizeof(state->expected), setup->generation);
  return 1;
}

static mpmc_shm_status validate_call(validate_fixture *state, const char *name,
                                     const mpmc_shm_nonce *expected) {
  remove_setup *setup = &state->setup;
  return mpmc_shm_remove_validate(setup->map, setup->layout.total_bytes,
                                  state->live, &setup->names, name,
                                  &setup->anchor, expected, &state->flags);
}

static void validate_ready(validate_fixture *state) {
  CHECK(validate_call(state, state->setup.name, NULL) == MPMC_SHM_OK);
  CHECK(state->flags.ready_compatible == 1);
  CHECK(state->flags.version_incompatible == 0);
}

static void validate_version_mismatch(validate_fixture *state) {
  state->header->version += 1U;
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_VERSION_MISMATCH);
  CHECK(state->flags.version_incompatible == 1);
  state->header->version -= 1U;
}

static void validate_abi_mismatch(validate_fixture *state) {
  state->header->abi += 1U;
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_VERSION_MISMATCH);
  state->header->abi -= 1U;
}

static void validate_kernel_abi_mismatch(validate_fixture *state) {
  state->header->kernel_abi += 1U;
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_VERSION_MISMATCH);
  state->header->kernel_abi -= 1U;
}

static void validate_kernel_abi64_mismatch(validate_fixture *state) {
  state->header->kernel_abi64 += 1U;
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_VERSION_MISMATCH);
  state->header->kernel_abi64 -= 1U;
}

static void validate_mode_flags_mismatch(validate_fixture *state) {
  state->header->mode_flags = 1U;
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_VERSION_MISMATCH);
  state->header->mode_flags = 0U;
}

static void validate_atomic_abi_mismatch(validate_fixture *state) {
  state->header->atomic_abi = 0U;
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_VERSION_MISMATCH);
  state->header->atomic_abi = mpmc_shm_atomic_abi();
}

static void validate_expected_nonce(validate_fixture *state) {
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_OK);
  state->expected.lo ^= 1U;
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_MISMATCH);
  state->expected.lo ^= 1U;
}

static void validate_header_generation(validate_fixture *state) {
  state->header->generation[0] ^= 1U;
  CHECK(validate_call(state, state->setup.name, NULL) == MPMC_SHM_CORRUPT);
  state->header->generation[0] ^= 1U;
}

static void validate_header_magic(validate_fixture *state) {
  state->header->magic = TEST_DEAD_MAGIC;
  CHECK(validate_call(state, state->setup.name, NULL) == MPMC_SHM_CORRUPT);
  state->header->magic = 0U;
  CHECK(validate_call(state, state->setup.name, NULL) == MPMC_SHM_OK);
  CHECK(validate_call(state, state->setup.name, &state->expected) ==
        MPMC_SHM_BUSY);
  __atomic_store_n(&state->header->magic, MPMC_SHM_MAGIC, __ATOMIC_RELEASE);
}

static void validate_live_record(validate_fixture *state) {
  remove_setup *setup = &state->setup;
  uint8_t zero = 0U;
  CHECK(pwrite(setup->live_fd, &zero, sizeof(zero), 0) == 1);
  CHECK(validate_call(state, setup->name, NULL) == MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_write_live_record(
            setup->live_fd, setup->live_nonce,
            (live_record_fields){MPMC_SHM_LIVE_CREATING,
                                 setup->names.public_hash}) == 1);
  CHECK(mpmc_shm_write_live_record(
            setup->live_fd, setup->live_nonce,
            (live_record_fields){MPMC_SHM_LIVE_CREATING,
                                 setup->names.public_hash + 1U}) == 1);
  CHECK(validate_call(state, setup->name, NULL) == MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_write_live_record(
            setup->live_fd, setup->live_nonce,
            (live_record_fields){MPMC_SHM_LIVE_CREATING,
                                 setup->names.public_hash}) == 1);
}

static void validate_live_revalidation(validate_fixture *state) {
  remove_setup *setup = &state->setup;
  unlink_fixture_sidecar(setup->dir, setup->names.live);
  CHECK(validate_call(state, setup->name, NULL) == MPMC_SHM_MISMATCH);
  close(setup->live_fd);
  setup->live_fd = mpmc_shm_open_sidecar(setup->dir_fd, setup->names.live);
  CHECK(setup->live_fd >= 0);
  state->live.fd = setup->live_fd;
  CHECK(mpmc_shm_write_live_record(
            setup->live_fd, setup->live_nonce,
            (live_record_fields){MPMC_SHM_LIVE_CREATING,
                                 setup->names.public_hash}) == 1);
}

static void validate_name_mismatch(validate_fixture *state) {
  char other[TEST_BUFFER_BYTES];
  CHECK(copy_text(other, sizeof(other), state->setup.name));
  CHECK(copy_text(other + strlen(other), sizeof(other) - strlen(other), "x"));
  CHECK(validate_call(state, other, NULL) == MPMC_SHM_MISMATCH);
}

static void validate_prefix_magic(validate_fixture *state) {
  mpmc_shm_prefix *prefix = (mpmc_shm_prefix *)state->setup.map;
  __atomic_store_n(&prefix->magic, 0U, __ATOMIC_RELEASE);
  CHECK(validate_call(state, state->setup.name, NULL) == MPMC_SHM_CORRUPT);
}

static void test_remove_validate_edges(void) {
  reset_faults();
  validate_fixture state;
  if (!open_validate_fixture(&state, "remove-validate")) {
    return;
  }
  validate_ready(&state);
  validate_version_mismatch(&state);
  validate_abi_mismatch(&state);
  validate_kernel_abi_mismatch(&state);
  validate_kernel_abi64_mismatch(&state);
  validate_mode_flags_mismatch(&state);
  validate_atomic_abi_mismatch(&state);
  validate_expected_nonce(&state);
  validate_header_generation(&state);
  validate_header_magic(&state);
  validate_live_record(&state);
  validate_live_revalidation(&state);
  validate_name_mismatch(&state);
  validate_prefix_magic(&state);
  close_remove_setup(&state.setup);
}

typedef struct act_fixture {
  remove_setup setup;
  mpmc_shm_header header;
} act_fixture;

static remove_fds act_fds(const remove_setup *setup) {
  remove_fds fds = {setup->shm_fd, setup->live_fd, setup->lock_fd,
                    setup->dir_fd};
  return fds;
}

static int open_act_fixture(act_fixture *state, const char *suffix) {
  CHECK(open_remove_setup(&state->setup, suffix));
  if (state->setup.shm_fd < 0) {
    close_remove_setup(&state->setup);
    return 0;
  }
  zero_bytes(&state->header, sizeof(state->header));
  return 1;
}

static mpmc_shm_status act_call(act_fixture *state, remove_flags flags) {
  return mpmc_shm_remove_act(&state->header, act_fds(&state->setup),
                             &state->setup.anchor, &state->setup.names, flags);
}

static void check_act_flock_error(act_fixture *state) {
  arm(FAULT_FLOCK, EIO);
  CHECK(act_call(state, (remove_flags){1, 0}) == MPMC_SHM_IO);
}

static void check_act_bad_names(act_fixture *state) {
  mpmc_shm_names bad_names;
  copy_bytes(&bad_names, sizeof(bad_names), &state->setup.names);
  CHECK(copy_text(bad_names.shm, sizeof(bad_names.shm), "invalid"));
  CHECK(mpmc_shm_remove_act(&state->header, act_fds(&state->setup),
                            &state->setup.anchor, &bad_names,
                            (remove_flags){1, 0}) == MPMC_SHM_MISMATCH);
}

static void check_act_holder(act_fixture *state) {
  CHECK(flock(state->setup.live_fd, LOCK_UN) == 0);
  int holder = open_private_file(state->setup.dir, state->setup.names.live,
                                 TEST_MODE_FILE_PRIVATE);
  CHECK(holder >= 0);
  if (holder < 0) {
    return;
  }
  CHECK(flock(holder, LOCK_EX) == 0);
  CHECK(act_call(state, (remove_flags){1, 0}) == MPMC_SHM_OK);
  CHECK(state->header.removed == 1U);
  state->header.removed = 0U;
  CHECK(act_call(state, (remove_flags){0, 1}) == MPMC_SHM_VERSION_MISMATCH);
  CHECK(act_call(state, (remove_flags){0, 0}) == MPMC_SHM_BUSY);
  CHECK(flock(holder, LOCK_UN) == 0);
  close(holder);
}

static void check_act_no_holder(act_fixture *state) {
  CHECK(act_call(state, (remove_flags){1, 0}) == MPMC_SHM_OK);
  CHECK(state->header.removed == 1U);
  int present = mpmc_shm_open_existing(state->setup.names.shm);
  CHECK(present < 0);
  if (present >= 0) {
    close(present);
  }
}

static void check_act_not_ready(act_fixture *state) {
  refresh_remove_object(&state->setup);
  CHECK(state->setup.shm_fd >= 0);
  state->header.removed = 0U;
  CHECK(act_call(state, (remove_flags){0, 0}) == MPMC_SHM_OK);
  CHECK(state->header.removed == 0U);
}

static void check_act_unlink_faults(act_fixture *state) {
  refresh_remove_object(&state->setup);
  CHECK(state->setup.shm_fd >= 0);
  arm(FAULT_SHM_UNLINK, EIO);
  CHECK(act_call(state, (remove_flags){1, 0}) == MPMC_SHM_IO);
  arm(FAULT_SHM_UNLINK, ENOENT);
  CHECK(act_call(state, (remove_flags){1, 0}) == MPMC_SHM_OK);
}

static void check_act_final_unlink(act_fixture *state) {
  refresh_remove_object(&state->setup);
  CHECK(state->setup.shm_fd >= 0);
  CHECK(act_call(state, (remove_flags){1, 0}) == MPMC_SHM_OK);
  int present = mpmc_shm_open_existing(state->setup.names.shm);
  CHECK(present < 0);
  if (present >= 0) {
    close(present);
  }
}

static void test_remove_act_edges(void) {
  reset_faults();
  act_fixture state;
  if (!open_act_fixture(&state, "remove-act")) {
    return;
  }
  check_act_flock_error(&state);
  check_act_bad_names(&state);
  check_act_holder(&state);
  check_act_no_holder(&state);
  check_act_not_ready(&state);
  check_act_unlink_faults(&state);
  check_act_final_unlink(&state);
  close_remove_setup(&state.setup);
}

/* ---- recover: descriptor validation, locks, witness objects, public path ---- */

static int create_preprefix_fixture(close_fixture *fixture,
                                    const char *suffix) {
  open_close_fixture(fixture, suffix);
  if (fixture->channel == NULL) {
    return 0;
  }
  mpmc_shm_test_corrupt_prefix(fixture->channel);
  mpmc_shm_close(fixture->channel);
  fixture->channel = NULL;
  return 1;
}

static void write_prefix_magic(int descriptor) {
  void *header_map = mmap(NULL, sizeof(uint64_t), PROT_READ | PROT_WRITE,
                          MAP_SHARED, descriptor, 0);
  CHECK(header_map != MAP_FAILED);
  if (header_map != MAP_FAILED) {
    uint64_t magic = MPMC_SHM_PREFIX_MAGIC;
    copy_bytes(header_map, sizeof(magic), &magic);
    (void)munmap(header_map, sizeof(magic));
  }
}

static void check_recover_fd_fstat_faults(int descriptor) {
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_recover_validate_fd(descriptor) == MPMC_SHM_IO);
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_size = -1;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_recover_validate_fd(descriptor) == MPMC_SHM_IO);
  faults.stat_remaining = 0;
}

static void check_recover_fd_sizes(int descriptor) {
  CHECK(mpmc_shm_recover_validate_fd(descriptor) == MPMC_SHM_MISMATCH);
  CHECK(ftruncate(descriptor, (off_t)(MPMC_SHM_RECOVERY_OFFSET +
                                      sizeof(mpmc_shm_recovery_witness))) == 0);
  CHECK(mpmc_shm_recover_validate_fd(descriptor) == MPMC_SHM_OK);
}

static void check_recover_fd_directory(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  int dir_fd = open_anchor_directory(dir);
  CHECK(dir_fd >= 0);
  if (dir_fd >= 0) {
    CHECK(mpmc_shm_recover_validate_fd(dir_fd) == MPMC_SHM_PERMISSION);
    close(dir_fd);
  }
  (void)rmdir(dir);
}

static void check_recover_fd_metadata_faults(int descriptor) {
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat.st_uid = geteuid() + 1;
  faults.stat.st_size = (off_t)TEST_SHM_MAP_BYTES;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_recover_validate_fd(descriptor) == MPMC_SHM_PERMISSION);
  faults.stat.st_uid = geteuid();
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_SHARED;
  faults.stat_remaining = 1;
  CHECK(mpmc_shm_recover_validate_fd(descriptor) == MPMC_SHM_PERMISSION);
  faults.stat_remaining = 0;
}

static void test_recover_validate_fd_edges(void) {
  reset_faults();
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  check_recover_fd_fstat_faults(descriptor);
  check_recover_fd_sizes(descriptor);
  check_recover_fd_directory();
  check_recover_fd_metadata_faults(descriptor);
  close(descriptor);
}

static void check_recover_lock_outcomes(int first, int second) {
  CHECK(mpmc_shm_recover_lock_live(first) == MPMC_SHM_OK);
  CHECK(flock(first, LOCK_UN) == 0);
  CHECK(flock(second, LOCK_EX) == 0);
  CHECK(mpmc_shm_recover_lock_live(first) == MPMC_SHM_BUSY);
  CHECK(flock(second, LOCK_UN) == 0);
  arm(FAULT_FLOCK, EIO);
  CHECK(mpmc_shm_recover_lock_live(first) == MPMC_SHM_IO);
}

static void check_recover_record_outcomes(int first) {
  mpmc_shm_names names;
  zero_bytes(&names, sizeof(names));
  names.public_hash = TEST_RECORD_HASH;
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_C, nonce, sizeof(nonce));
  mpmc_shm_live_record record;
  zero_bytes(&record, sizeof(record));
  CHECK(mpmc_shm_write_live_record(
            first, nonce,
            (live_record_fields){MPMC_SHM_LIVE_CREATING, names.public_hash}) ==
        1);
  CHECK(mpmc_shm_recover_record_valid(first, &names, &record) == 1);
  CHECK(ftruncate(first, 0) == 0);
  CHECK(mpmc_shm_recover_record_valid(first, &names, &record) == 0);
  CHECK(mpmc_shm_write_live_record(
            first, nonce,
            (live_record_fields){MPMC_SHM_LIVE_CREATING,
                                 names.public_hash + 1U}) == 1);
  CHECK(mpmc_shm_recover_record_valid(first, &names, &record) == 0);
  CHECK(mpmc_shm_write_live_record(
            first, nonce,
            (live_record_fields){MPMC_SHM_LIVE_COMMITTED, names.public_hash}) ==
        1);
  CHECK(mpmc_shm_recover_record_valid(first, &names, &record) == 0);
}

static void test_recover_lock_and_record_edges(void) {
  reset_faults();
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  int first = open_private_file(dir, "recover-live", TEST_MODE_FILE_PRIVATE);
  int second = open_private_file(dir, "recover-live", TEST_MODE_FILE_PRIVATE);
  CHECK(first >= 0);
  CHECK(second >= 0);
  if (first >= 0 && second >= 0) {
    check_recover_lock_outcomes(first, second);
    check_recover_record_outcomes(first);
  }
  if (second >= 0) {
    close(second);
  }
  if (first >= 0) {
    close(first);
  }
  unlink_fixture_sidecar(dir, "recover-live");
  (void)rmdir(dir);
}

typedef struct recover_object_fixture {
  remove_setup setup;
  mpmc_shm_live_record record;
} recover_object_fixture;

static int open_recover_object_fixture(recover_object_fixture *state,
                                       const char *suffix) {
  CHECK(open_remove_setup(&state->setup, suffix));
  if (state->setup.shm_fd < 0) {
    close_remove_setup(&state->setup);
    return 0;
  }
  zero_bytes(&state->record, sizeof(state->record));
  fill_bytes(TEST_PATTERN_A, state->setup.live_nonce,
             sizeof(state->setup.live_nonce));
  copy_bytes(state->record.nonce, sizeof(state->record.nonce),
             state->setup.live_nonce);
  return 1;
}

static void prepare_recover_object(recover_object_fixture *state) {
  refresh_remove_object(&state->setup);
  CHECK(state->setup.shm_fd >= 0);
  CHECK(mpmc_shm_write_recovery_witness(
            state->setup.shm_fd, state->setup.live_nonce,
            state->setup.anchor.nonce, state->setup.names.public_hash) == 1);
}

static void check_recover_object_success(recover_object_fixture *state) {
  prepare_recover_object(state);
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &state->setup.names) == MPMC_SHM_OK);
  int present = mpmc_shm_open_existing(state->setup.names.shm);
  CHECK(present < 0);
  if (present >= 0) {
    close(present);
  }
}

static void check_recover_object_mismatches(recover_object_fixture *state) {
  prepare_recover_object(state);
  state->record.nonce[0] ^= 1U;
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &state->setup.names) == MPMC_SHM_MISMATCH);
  state->record.nonce[0] ^= 1U;
  mpmc_shm_anchor_info bad_anchor;
  copy_bytes(&bad_anchor, sizeof(bad_anchor), &state->setup.anchor);
  bad_anchor.nonce[0] ^= 1U;
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &bad_anchor,
                                &state->setup.names) == MPMC_SHM_MISMATCH);
  mpmc_shm_names bad_names;
  copy_bytes(&bad_names, sizeof(bad_names), &state->setup.names);
  bad_names.public_hash ^= 1U;
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &bad_names) == MPMC_SHM_MISMATCH);
}

static void check_recover_object_still_named(recover_object_fixture *state) {
  prepare_recover_object(state);
  (void)shm_unlink(state->setup.names.shm);
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &state->setup.names) == MPMC_SHM_MISMATCH);
}

static void check_recover_object_prefix(recover_object_fixture *state) {
  prepare_recover_object(state);
  write_prefix_magic(state->setup.shm_fd);
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &state->setup.names) == MPMC_SHM_CORRUPT);
}

static void check_recover_object_unlink_faults(recover_object_fixture *state) {
  prepare_recover_object(state);
  arm(FAULT_SHM_UNLINK, EIO);
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &state->setup.names) == MPMC_SHM_IO);
  int present = mpmc_shm_open_existing(state->setup.names.shm);
  CHECK(present >= 0);
  if (present >= 0) {
    close(present);
  }
  arm(FAULT_SHM_UNLINK, ENOENT);
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &state->setup.names) == MPMC_SHM_OK);
}

static void check_recover_object_mmap_fault(recover_object_fixture *state) {
  prepare_recover_object(state);
  arm(FAULT_MMAP, ENOMEM);
  CHECK(mpmc_shm_recover_object(state->setup.shm_fd, &state->record,
                                &state->setup.anchor,
                                &state->setup.names) == MPMC_SHM_IO);
}

static void test_recover_object_edges(void) {
  reset_faults();
  recover_object_fixture state;
  if (!open_recover_object_fixture(&state, "recover-object")) {
    return;
  }
  check_recover_object_success(&state);
  check_recover_object_mismatches(&state);
  check_recover_object_still_named(&state);
  check_recover_object_prefix(&state);
  check_recover_object_unlink_faults(&state);
  check_recover_object_mmap_fault(&state);
  close_remove_setup(&state.setup);
}

static void run_recover_success_case(void) {
  close_fixture fixture;
  char internal[MPMC_SHM_NAME_SHM_BYTES];
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-success")) {
    close_fixture_destroy(&fixture);
    return;
  }
  CHECK(mpmc_shm_test_internal_name(fixture.name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_OK);
  CHECK(error == MPMC_SHM_OK);
  int present = mpmc_shm_open_existing(internal);
  CHECK(present < 0);
  if (present >= 0) {
    close(present);
  }
  close_fixture_destroy(&fixture);
}

static void run_recover_missing_case(void) {
  close_fixture fixture;
  char internal[MPMC_SHM_NAME_SHM_BYTES];
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-missing")) {
    close_fixture_destroy(&fixture);
    return;
  }
  CHECK(mpmc_shm_test_internal_name(fixture.name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  (void)shm_unlink(internal);
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_NOT_FOUND);
  CHECK(error == MPMC_SHM_NOT_FOUND);
  close_fixture_destroy(&fixture);
}

static void run_recover_open_permission_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-permission")) {
    close_fixture_destroy(&fixture);
    return;
  }
  arm(FAULT_SHM_OPEN, EACCES);
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_PERMISSION);
  CHECK(error == MPMC_SHM_PERMISSION);
  close_fixture_destroy(&fixture);
}

static void run_recover_short_object_case(void) {
  close_fixture fixture;
  char internal[MPMC_SHM_NAME_SHM_BYTES];
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-short")) {
    close_fixture_destroy(&fixture);
    return;
  }
  CHECK(mpmc_shm_test_internal_name(fixture.name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  CHECK(reset_named_shm(internal, TEST_SHM_HEADER_ONLY_BYTES) == 0);
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_MISMATCH);
  CHECK(error == MPMC_SHM_MISMATCH);
  close_fixture_destroy(&fixture);
}

static void run_recover_record_state_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-state")) {
    close_fixture_destroy(&fixture);
    return;
  }
  int live_fd =
      open_private_file(fixture.dir, fixture.live_name, TEST_MODE_FILE_PRIVATE);
  CHECK(live_fd >= 0);
  if (live_fd >= 0) {
    mpmc_shm_live_record record;
    zero_bytes(&record, sizeof(record));
    CHECK(mpmc_shm_read_live_record(live_fd, &record) == 1);
    CHECK(mpmc_shm_write_live_record(
              live_fd, record.nonce,
              (live_record_fields){MPMC_SHM_LIVE_COMMITTED,
                                   record.name_hash}) == 1);
    close(live_fd);
  }
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_MISMATCH);
  CHECK(error == MPMC_SHM_MISMATCH);
  close_fixture_destroy(&fixture);
}

static void run_recover_anchor_revalidate_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-anchor")) {
    close_fixture_destroy(&fixture);
    return;
  }
  /* open_namespace_lock revalidates the anchor too.  Skip that stat and fail
   * the caller's second revalidation. */
#if defined(__APPLE__)
  faults.skip[FAULT_STAT] = 1;
#else
  faults.skip[FAULT_STAT] = 2;
#endif
  faults.remaining[FAULT_STAT] = 1;
  faults.error[FAULT_STAT] = EIO;
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_MISMATCH);
  CHECK(error == MPMC_SHM_MISMATCH);
  faults.skip[FAULT_STAT] = 0;
  faults.remaining[FAULT_STAT] = 0;
  close_fixture_destroy(&fixture);
}

static void run_recover_build_names_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-build")) {
    close_fixture_destroy(&fixture);
    return;
  }
#if defined(__APPLE__)
  arm(FAULT_SYSCONF, EIO);
#else
  arm_after(FAULT_OPEN, ENOENT);
#endif
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_UNSUPPORTED);
  CHECK(error == MPMC_SHM_UNSUPPORTED);
  close_fixture_destroy(&fixture);
}

static void run_recover_open_live_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-live-open")) {
    close_fixture_destroy(&fixture);
    return;
  }
  faults.skip[FAULT_OPENAT] = TEST_SKIP_OPENAT_LIVE;
  faults.remaining[FAULT_OPENAT] = 1;
  faults.error[FAULT_OPENAT] = ENOENT;
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_NOT_FOUND);
  CHECK(error == MPMC_SHM_NOT_FOUND);
  faults.skip[FAULT_OPENAT] = 0;
  faults.remaining[FAULT_OPENAT] = 0;
  close_fixture_destroy(&fixture);
}

static void run_recover_lock_busy_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-busy")) {
    close_fixture_destroy(&fixture);
    return;
  }
  int holder =
      open_private_file(fixture.dir, fixture.live_name, TEST_MODE_FILE_PRIVATE);
  CHECK(holder >= 0);
  if (holder >= 0) {
    CHECK(flock(holder, LOCK_EX) == 0);
    CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_BUSY);
    CHECK(error == MPMC_SHM_BUSY);
    CHECK(flock(holder, LOCK_UN) == 0);
    close(holder);
  }
  close_fixture_destroy(&fixture);
}

static void run_recover_live_revalidate_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-revalidate")) {
    close_fixture_destroy(&fixture);
    return;
  }
  faults.skip[FAULT_FSTATFS] = TEST_SKIP_FSTATFS_LIVE;
  faults.remaining[FAULT_FSTATFS] = 1;
  faults.error[FAULT_FSTATFS] = EIO;
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_MISMATCH);
  CHECK(error == MPMC_SHM_MISMATCH);
  faults.skip[FAULT_FSTATFS] = 0;
  faults.remaining[FAULT_FSTATFS] = 0;
  close_fixture_destroy(&fixture);
}

static void run_recover_anchor_resolve_case(void) {
  close_fixture fixture;
  mpmc_shm_status error = MPMC_SHM_OK;
  if (!create_preprefix_fixture(&fixture, "recover-resolve")) {
    close_fixture_destroy(&fixture);
    return;
  }
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", "relative");
  CHECK(mpmc_shm_recover(fixture.name, &error) == MPMC_SHM_IO);
  CHECK(error == MPMC_SHM_IO);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", fixture.dir);
  close_fixture_destroy(&fixture);
}

static void test_recover_public_paths(void) {
  reset_faults();
  mpmc_shm_status error = MPMC_SHM_OK;
  CHECK(mpmc_shm_recover("bad/name", &error) == MPMC_SHM_INVALID_NAME);
  CHECK(error == MPMC_SHM_INVALID_NAME);
  run_recover_success_case();
  run_recover_missing_case();
  run_recover_open_permission_case();
  run_recover_short_object_case();
  run_recover_record_state_case();
  run_recover_anchor_revalidate_case();
  run_recover_build_names_case();
  run_recover_open_live_case();
  run_recover_lock_busy_case();
  run_recover_live_revalidate_case();
  run_recover_anchor_resolve_case();
}

static void fill_valid_prefix(mpmc_shm_prefix *prefix, const char *name,
                              const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                              const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                              const uint8_t generation[MPMC_SHM_NONCE_BYTES],
                              const mpmc_shm_layout *layout) {
  zero_bytes(prefix, sizeof(*prefix));
  mpmc_shm_write_prefix(prefix, name, anchor_nonce, live_nonce, generation,
                        layout);
}

/* Fill a valid, published header that agrees with layout and name. */
static void fill_valid_header(mpmc_shm_header *header, const char *name,
                              const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                              const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                              const uint8_t generation[MPMC_SHM_NONCE_BYTES],
                              const mpmc_shm_layout *layout) {
  zero_bytes(header, sizeof(*header));
  mpmc_shm_write_header(header, name, anchor_nonce, live_nonce, generation,
                        layout);
  __atomic_store_n(&header->magic, MPMC_SHM_MAGIC, __ATOMIC_RELEASE);
  __atomic_store_n(&header->removed, 0, __ATOMIC_RELAXED);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_prefix_validation_edges(void) {
  mpmc_shm_layout layout;
  CHECK(mpmc_shm_compute_layout(2, TEST_SLOT_SIZE, &layout) == MPMC_SHM_OK);
  const char name[] = "prefix";
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, anchor_nonce, sizeof(anchor_nonce));
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));

  mpmc_shm_prefix prefix;
  fill_valid_prefix(&prefix, name, anchor_nonce, live_nonce, generation,
                    &layout);
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 1);
  /* The object may be larger than the claimed layout. */
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes + 1U) == 1);

  prefix.magic = 0;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.magic = MPMC_SHM_PREFIX_MAGIC;
  prefix.version = MPMC_SHM_PREFIX_VERSION + 1U;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.version = MPMC_SHM_PREFIX_VERSION;
  prefix.prefix_bytes = MPMC_SHM_PREFIX_BYTES - 1U;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.prefix_bytes = MPMC_SHM_PREFIX_BYTES;
  prefix.name_len = 0;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.name_len = MPMC_SHM_NAME_MAX + 1U;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.name_len = (uint32_t)strlen(name);
  prefix.header_bytes = MPMC_SHM_PREFIX_BYTES - 1U;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.header_bytes = (uint64_t)MPMC_SHM_HEADER_BYTES;
  prefix.total_bytes = prefix.header_bytes - 1U;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.total_bytes = layout.total_bytes;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes - 1U) == 0);
  prefix.total_bytes = layout.total_bytes + 1U;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
  prefix.total_bytes = layout.total_bytes;
  prefix.header_bytes = layout.total_bytes + 1U;
  CHECK(mpmc_shm_prefix_valid(&prefix, layout.total_bytes) == 0);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_prefix_identity_and_header_matching(void) {
  mpmc_shm_layout layout;
  CHECK(mpmc_shm_compute_layout(2, TEST_SLOT_SIZE, &layout) == MPMC_SHM_OK);
  const char name[] = "identity";
  size_t name_len = strlen(name);
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, anchor_nonce, sizeof(anchor_nonce));
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));

  mpmc_shm_prefix prefix;
  fill_valid_prefix(&prefix, name, anchor_nonce, live_nonce, generation,
                    &layout);
  CHECK(mpmc_shm_prefix_identity_matches(&prefix, name, anchor_nonce,
                                         live_nonce) == 1);
  CHECK(mpmc_shm_prefix_identity_matches(&prefix, name, anchor_nonce, NULL) ==
        1);
  prefix.name_len = (uint32_t)name_len + 1U;
  CHECK(mpmc_shm_prefix_identity_matches(&prefix, name, anchor_nonce,
                                         live_nonce) == 0);
  prefix.name_len = (uint32_t)name_len;
  prefix.name[0] = (uint8_t)'x';
  CHECK(mpmc_shm_prefix_identity_matches(&prefix, name, anchor_nonce,
                                         live_nonce) == 0);
  prefix.name[0] = (uint8_t)name[0];
  prefix.anchor_nonce[0] ^= 1U;
  CHECK(mpmc_shm_prefix_identity_matches(&prefix, name, anchor_nonce,
                                         live_nonce) == 0);
  prefix.anchor_nonce[0] ^= 1U;
  prefix.live_nonce[0] ^= 1U;
  CHECK(mpmc_shm_prefix_identity_matches(&prefix, name, anchor_nonce,
                                         live_nonce) == 0);
  prefix.live_nonce[0] ^= 1U;

  mpmc_shm_header header;
  fill_valid_header(&header, name, anchor_nonce, live_nonce, generation,
                    &layout);
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 1);
  header.name_len = 0;
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 0);
  header.name_len = prefix.name_len;
  header.name[0] = (uint8_t)'x';
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 0);
  header.name[0] = prefix.name[0];
  header.generation[0] ^= 1U;
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 0);
  header.generation[0] ^= 1U;
  header.anchor_nonce[0] ^= 1U;
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 0);
  header.anchor_nonce[0] ^= 1U;
  header.live_nonce[0] ^= 1U;
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 0);
  header.live_nonce[0] ^= 1U;
  header.total_bytes ^= 1U;
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 0);
  header.total_bytes ^= 1U;
  header.header_bytes ^= 1U;
  CHECK(mpmc_shm_header_prefix_matches(&header, &prefix) == 0);
  header.header_bytes ^= 1U;

  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 1);
  uint64_t *mutable_header_words = (uint64_t *)&header;
  (void)mutable_header_words;
  header.header_bytes ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.header_bytes ^= 1U;
  header.total_bytes ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.total_bytes ^= 1U;
  header.slots ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.slots ^= 1U;
  header.slot_size ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.slot_size ^= 1U;
  header.slot_stride ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.slot_stride ^= 1U;
  header.data_off ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.data_off ^= 1U;
  header.dataq_off ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.dataq_off ^= 1U;
  header.freeq_off ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.freeq_off ^= 1U;
  header.dataq_bytes ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.dataq_bytes ^= 1U;
  header.freeq_bytes ^= 1U;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.freeq_bytes ^= 1U;
  header.name_len = 0;
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
  header.name_len = prefix.name_len;
  header.name[0] = (uint8_t)'x';
  CHECK(mpmc_shm_compute_matches_header(&header, &layout, name) == 0);
}

static void fill_valid_queue(mpmc_queue *queue) {
  const uint64_t capacity = 2;
  zero_bytes(queue, sizeof(*queue));
  queue->magic = MPMC_MAGIC;
  queue->version = MPMC_VERSION;
  queue->abi_tag = MPMC_ABI_TAG;
  queue->cell_bytes = (uint32_t)sizeof(mpmc_cell);
  queue->capacity = capacity;
  queue->mask = capacity - 1U;
  queue->limit = (UINT64_C(1) << (unsigned)MPMC_SHM_U64_HIGH_BIT) - capacity;
  queue->slot_bytes = MPMC_SLOT_BYTES;
  queue->header_bytes = MPMC_HEADER_BYTES;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_queue_validation_edges(void) {
  _Alignas(MPMC_SLOT_BYTES) mpmc_queue queue;
  fill_valid_queue(&queue);
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 1);
  CHECK(mpmc_shm_queue_valid(NULL, 2) == 0);
  CHECK(mpmc_shm_queue_valid((const mpmc_queue *)((const uint8_t *)&queue + 1U),
                             2) == 0);
  queue.magic = 0;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.magic = MPMC_MAGIC;
  queue.version = MPMC_VERSION + 1U;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.version = MPMC_VERSION;
  queue.abi_tag = MPMC_ABI_TAG + 1U;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.abi_tag = MPMC_ABI_TAG;
  queue.cell_bytes = (uint32_t)sizeof(mpmc_cell) + 1U;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.cell_bytes = (uint32_t)sizeof(mpmc_cell);
  queue.capacity = 4;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.capacity = 2;
  queue.mask = 3;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.mask = 1;
  queue.slot_bytes = MPMC_SLOT_BYTES + 1U;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.slot_bytes = MPMC_SLOT_BYTES;
  queue.header_bytes = MPMC_HEADER_BYTES + 1U;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);
  queue.header_bytes = MPMC_HEADER_BYTES;
  queue.limit ^= 1U;
  CHECK(mpmc_shm_queue_valid(&queue, 2) == 0);

  _Alignas(MPMC_SLOT_BYTES) uint8_t storage[2U * MPMC_HEADER_BYTES];
  mpmc_shm_layout layout;
  zero_bytes(&layout, sizeof(layout));
  layout.slots = 2;
  layout.dataq_off = 0;
  layout.freeq_off = MPMC_HEADER_BYTES;
  mpmc_queue *dataq = (mpmc_queue *)storage;
  mpmc_queue *freeq = (mpmc_queue *)(storage + MPMC_HEADER_BYTES);
  fill_valid_queue(dataq);
  fill_valid_queue(freeq);
  CHECK(mpmc_shm_validate_queues(storage, &layout) == 1);
  freeq->magic = 0;
  CHECK(mpmc_shm_validate_queues(storage, &layout) == 0);
  dataq->magic = 0;
  freeq->magic = MPMC_MAGIC;
  CHECK(mpmc_shm_validate_queues(storage, &layout) == 0);
}

static int create_named_shm(const char *name, uint64_t bytes) {
  int descriptor = mpmc_shm_create_exclusive(name);
  CHECK(descriptor >= 0);
  if (descriptor >= 0 && bytes != 0) {
    CHECK(ftruncate(descriptor, (off_t)bytes) == 0);
  }
  return descriptor;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_shm_fd_still_named_edges(void) {
  char name[TEST_BUFFER_BYTES];
  CHECK(format_unique_name(name, sizeof(name)));
  int descriptor = create_named_shm(name, MPMC_SHM_PREFIX_BYTES);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_shm_fd_still_named(descriptor, name) == 1);
  /* The open descriptors vanish from the name; the second open fails. */
  CHECK(shm_unlink(name) == 0);
  CHECK(mpmc_shm_shm_fd_still_named(descriptor, name) == 0);
  int again = create_named_shm(name, MPMC_SHM_PREFIX_BYTES);
  CHECK(again >= 0);
  struct stat opened;
  struct stat named;
  CHECK(fstat(descriptor, &opened) == 0);
  CHECK(fstat(again, &named) == 0);
  /* Both injected entries start from the open descriptor's metadata, so each
   * case below differs in exactly the one field it is about.  Deriving the
   * second entry from the first keeps the difference guaranteed: tmpfs hands
   * the unlinked inode's successor to the recreated object, so flipping that
   * successor's low bit can land exactly on the open descriptor's inode and
   * make the injected pair identical. */
  struct stat same_identity = opened;
  /* Different device ids make the identity comparison fail at the first test. */
  faults.stat_sequence[0] = same_identity;
  faults.stat_sequence[1] = same_identity;
  flip_device_id(&faults.stat_sequence[1].st_dev);
  faults.stat_sequence_remaining = 2;
  CHECK(mpmc_shm_shm_fd_still_named(descriptor, name) == 0);
  /* Same device but a different inode fails the second comparison. */
  faults.stat_sequence[0] = same_identity;
  faults.stat_sequence[1] = same_identity;
  faults.stat_sequence[1].st_ino ^= 1U;
  faults.stat_sequence_remaining = 2;
  CHECK(mpmc_shm_shm_fd_still_named(descriptor, name) == 0);
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_shm_fd_still_named(descriptor, name) == 0);
  /* First fstat succeeds; the identity fstat of the reopened descriptor fails. */
  arm_after(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_shm_fd_still_named(descriptor, name) == 0);
  if (again >= 0) {
    close(again);
  }
  CHECK(shm_unlink(name) == 0);
  close(descriptor);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_create_exclusive_edges(void) {
  char name[TEST_BUFFER_BYTES];
  CHECK(format_unique_name(name, sizeof(name)));
  int descriptor = mpmc_shm_create_exclusive(name);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(mpmc_shm_create_exclusive(name) == -1);
  CHECK(errno == EEXIST);
  CHECK(shm_unlink(name) == 0);

  mpmc_shm_test_arm_shm_open_eexist(1);
  CHECK(mpmc_shm_create_exclusive(name) == -1);
  CHECK(errno == EEXIST);
  mpmc_shm_test_arm_shm_open_eexist(0);

  arm(FAULT_FCNTL, EBADF);
  faults.fcntl_fail_command = F_SETFD;
  CHECK(mpmc_shm_create_exclusive(name) == -1);
  CHECK(errno == EBADF);
  int gone = shm_open(name, O_RDWR, 0);
  CHECK(gone < 0);
  faults.fcntl_fail_command = -1;

  /* A failed identity check leaves the object in place. */
  CHECK(format_unique_name(name, sizeof(name)));
  arm(FAULT_FCNTL, EBADF);
  faults.fcntl_fail_command = F_SETFD;
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_create_exclusive(name) == -1);
  CHECK(errno == EBADF);
  int present = shm_open(name, O_RDWR, 0);
  CHECK(present >= 0);
  if (present >= 0) {
    close(present);
  }
  CHECK(shm_unlink(name) == 0);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_create_probe_resize_validate_commit(void) {
  mpmc_shm_layout layout;
  CHECK(mpmc_shm_compute_layout(2, TEST_SLOT_SIZE, &layout) == MPMC_SHM_OK);
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, anchor_nonce, sizeof(anchor_nonce));
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));
  char name[TEST_BUFFER_BYTES];
  CHECK(format_unique_name(name, sizeof(name)));
  mpmc_shm_names names;
  zero_bytes(&names, sizeof(names));
  CHECK(copy_text(names.shm, sizeof(names.shm), name));

  CHECK(mpmc_shm_create_probe_absent(&names) == MPMC_SHM_OK);
  int existing = create_named_shm(name, MPMC_SHM_PREFIX_BYTES);
  CHECK(existing >= 0);
  CHECK(mpmc_shm_create_probe_absent(&names) == MPMC_SHM_NAME_COLLISION);
  if (existing >= 0) {
    close(existing);
  }
  CHECK(shm_unlink(name) == 0);
  arm(FAULT_SHM_OPEN, EACCES);
  CHECK(mpmc_shm_create_probe_absent(&names) == MPMC_SHM_PERMISSION);

  CHECK(format_unique_name(name, sizeof(name)));
  CHECK(copy_text(names.shm, sizeof(names.shm), name));
  int descriptor = create_named_shm(name, 0);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    CHECK(mpmc_shm_create_resize(descriptor, &layout) == MPMC_SHM_OK);
    arm(FAULT_FTRUNCATE, EIO);
    CHECK(mpmc_shm_create_resize(descriptor, &layout) == MPMC_SHM_IO);
    CHECK(mpmc_shm_create_validate(descriptor, &layout) == MPMC_SHM_OK);
    CHECK(mpmc_shm_create_validate(-1, &layout) == MPMC_SHM_IO);
    CHECK(mpmc_shm_create_commit_prefix(descriptor, name, anchor_nonce,
                                        live_nonce, generation,
                                        &layout) == MPMC_SHM_OK);
    arm(FAULT_MMAP, ENOMEM);
    CHECK(mpmc_shm_create_commit_prefix(descriptor, name, anchor_nonce,
                                        live_nonce, generation,
                                        &layout) == MPMC_SHM_IO);
    CHECK(shm_unlink(name) == 0);
    close(descriptor);
  }

  CHECK(format_unique_name(name, sizeof(name)));
  int short_descriptor = create_named_shm(name, MPMC_SHM_PREFIX_BYTES);
  CHECK(short_descriptor >= 0);
  if (short_descriptor >= 0) {
    CHECK(mpmc_shm_create_validate(short_descriptor, &layout) ==
          MPMC_SHM_CORRUPT);
    close(short_descriptor);
  }
  CHECK(shm_unlink(name) == 0);
}

typedef struct internals_fixture {
  char dir[MPMC_SHM_PATH_MAX];
  mpmc_shm_anchor_info anchor;
  mpmc_shm_names names;
  mpmc_shm_layout layout;
  int dir_fd;
  int live_fd;
} internals_fixture;

static int fixture_open(internals_fixture *fixture, const char *name) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_D, nonce, sizeof(nonce));
  fixture->dir_fd = -1;
  fixture->live_fd = -1;
  zero_bytes(&fixture->names, sizeof(fixture->names));
  fixture->dir_fd =
      setup_anchor(&fixture->anchor, fixture->dir, sizeof(fixture->dir), nonce);
  if (fixture->dir_fd < 0) {
    return 0;
  }
  if (mpmc_shm_build_names(name, &fixture->anchor, &fixture->names) !=
      MPMC_SHM_OK) {
    close(fixture->dir_fd);
    fixture->dir_fd = -1;
    return 0;
  }
  if (mpmc_shm_compute_layout(2, TEST_SLOT_SIZE, &fixture->layout) !=
      MPMC_SHM_OK) {
    close(fixture->dir_fd);
    fixture->dir_fd = -1;
    return 0;
  }
  fixture->live_fd =
      mpmc_shm_open_sidecar(fixture->dir_fd, fixture->names.live);
  return fixture->live_fd >= 0;
}

static void fixture_close(internals_fixture *fixture) {
  if (fixture->live_fd >= 0) {
    close(fixture->live_fd);
    fixture->live_fd = -1;
  }
  if (fixture->dir_fd >= 0) {
    close(fixture->dir_fd);
    fixture->dir_fd = -1;
  }
  (void)shm_unlink(fixture->names.shm);
  char path[MPMC_SHM_PATH_MAX];
  if (join_path(path, sizeof(path), fixture->dir, "anchor")) {
    (void)unlink(path);
  }
  if (join_path(path, sizeof(path), fixture->dir, fixture->names.live)) {
    (void)unlink(path);
  }
  if (join_path(path, sizeof(path), fixture->dir, fixture->names.lock)) {
    (void)unlink(path);
  }
  (void)unlink(fixture->dir);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_connect_create_attach_lifecycle(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", dir);
  char name[TEST_BUFFER_BYTES];
  mpmc_test_name(name, sizeof(name), "internals", "lifecycle");
  mpmc_shm_config config =
      mpmc_test_config((mpmc_test_geometry){2, TEST_SLOT_SIZE});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *first = mpmc_shm_connect(name, &config, &err);
  CHECK(first != NULL);
  CHECK(err == MPMC_SHM_OK);
  mpmc_shm *second = mpmc_shm_connect(name, &config, &err);
  CHECK(second != NULL);
  CHECK(err == MPMC_SHM_OK);
  if (first != NULL && second != NULL) {
    CHECK(mpmc_shm_send(first, "x", 1) == MPMC_SHM_OK);
    mpmc_shm_message message;
    zero_bytes(&message, sizeof(message));
    CHECK(mpmc_shm_try_recv(second, &message) == MPMC_SHM_OK);
    CHECK(message.len == 1 && message.data[0] == 'x');
    CHECK(mpmc_shm_release(second, &message) == MPMC_SHM_OK);
  }
  mpmc_shm_close(second);
  mpmc_shm_close(first);
  {
    mpmc_shm_status remove_status = mpmc_shm_remove(name, &err);
    CHECK(remove_status == MPMC_SHM_OK || remove_status == MPMC_SHM_NOT_FOUND);
  }
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  (void)unlink(dir);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_connect_reclaim_crash(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  test_env_set("MPMC_SHM_TEST_ANCHOR_DIR", dir);
  char name[TEST_BUFFER_BYTES];
  mpmc_test_name(name, sizeof(name), "internals", "reclaim");
  mpmc_shm_config config =
      mpmc_test_config((mpmc_test_geometry){2, TEST_SLOT_SIZE});
  /* fork() returns the same 32-bit signed integer on every supported target;
   * the macOS include-cleaner model maps pid_t to no header. */
  int pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    mpmc_shm_status err = MPMC_SHM_OK;
    mpmc_shm *channel = mpmc_shm_connect(name, &config, &err);
    _exit(channel == NULL ? 2 : 0);
  }
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &config, &err);
  CHECK(channel != NULL);
  CHECK(err == MPMC_SHM_OK);
  mpmc_shm_close(channel);
  {
    mpmc_shm_status remove_status = mpmc_shm_remove(name, &err);
    CHECK(remove_status == MPMC_SHM_OK || remove_status == MPMC_SHM_NOT_FOUND);
  }
  test_env_unset("MPMC_SHM_TEST_ANCHOR_DIR");
  (void)unlink(dir);
}

static void test_create_handle_edges(void) {
  char name[TEST_BUFFER_BYTES];
  mpmc_test_name(name, sizeof(name), "internals", "handle");
  internals_fixture fixture;
  CHECK(fixture_open(&fixture, name) == 1);
  int shm_fd = create_named_shm(fixture.names.shm, fixture.layout.total_bytes);
  CHECK(shm_fd >= 0);
  mpmc_shm *channel = NULL;
  arm(FAULT_CALLOC, ENOMEM);
  CHECK(mpmc_shm_create_handle(shm_fd, fixture.live_fd, NULL, &fixture.layout,
                               &fixture.names, &fixture.anchor,
                               fixture.anchor.nonce, fixture.anchor.nonce,
                               fixture.anchor.nonce, &channel) == MPMC_SHM_IO);
  arm(FAULT_FLOCK, EIO);
  CHECK(mpmc_shm_create_handle(shm_fd, fixture.live_fd, NULL, &fixture.layout,
                               &fixture.names, &fixture.anchor,
                               fixture.anchor.nonce, fixture.anchor.nonce,
                               fixture.anchor.nonce, &channel) == MPMC_SHM_IO);
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_create_handle(shm_fd, fixture.live_fd, NULL, &fixture.layout,
                               &fixture.names, &fixture.anchor,
                               fixture.anchor.nonce, fixture.anchor.nonce,
                               fixture.anchor.nonce, &channel) == MPMC_SHM_IO);
  /* The live stat succeeds and the shared-memory stat fails. */
  arm_after(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_create_handle(shm_fd, fixture.live_fd, NULL, &fixture.layout,
                               &fixture.names, &fixture.anchor,
                               fixture.anchor.nonce, fixture.anchor.nonce,
                               fixture.anchor.nonce, &channel) == MPMC_SHM_IO);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_create_rollback_edges(void) {
  char name[TEST_BUFFER_BYTES];
  mpmc_test_name(name, sizeof(name), "internals", "rollback");
  internals_fixture fixture;
  CHECK(fixture_open(&fixture, name) == 1);
  int shm_fd = create_named_shm(fixture.names.shm, fixture.layout.total_bytes);
  CHECK(shm_fd >= 0);
  void *base = mmap(NULL, fixture.layout.total_bytes, PROT_READ | PROT_WRITE,
                    MAP_SHARED, shm_fd, 0);
  CHECK(base != MAP_FAILED);
  mpmc_shm_create_rollback(shm_fd, base, &fixture.names, &fixture.layout);
  int gone = shm_open(fixture.names.shm, O_RDWR, 0);
  CHECK(gone < 0);
  int anonymous = make_temp_file();
  CHECK(anonymous >= 0);
  if (anonymous >= 0) {
    close(anonymous);
  }
  mpmc_shm_create_rollback(-1, MAP_FAILED, &fixture.names, &fixture.layout);
  int again = create_named_shm(fixture.names.shm, 0);
  CHECK(again >= 0);
  if (again >= 0) {
    CHECK(shm_unlink(fixture.names.shm) == 0);
    mpmc_shm_create_rollback(again, MAP_FAILED, &fixture.names,
                             &fixture.layout);
    CHECK(fcntl(again, F_GETFD) == -1);
  }
  fixture_close(&fixture);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_create_fresh_edges(void) {
  char name[TEST_BUFFER_BYTES];
  mpmc_shm *channel = NULL;

  mpmc_test_name(name, sizeof(name), "internals", "freshok");
  internals_fixture fixture;
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor, &channel) == MPMC_SHM_OK);
  CHECK(channel != NULL);
  if (channel != NULL) {
    fixture.live_fd = -1;
    mpmc_shm_close(channel);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "fresheio");
  CHECK(fixture_open(&fixture, name) == 1);
  arm(FAULT_OPEN, EIO);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor, &channel) == MPMC_SHM_IO);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "freshcoll");
  CHECK(fixture_open(&fixture, name) == 1);
  int collision = create_named_shm(fixture.names.shm, MPMC_SHM_PREFIX_BYTES);
  CHECK(collision >= 0);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor,
                              &channel) == MPMC_SHM_NAME_COLLISION);
  if (collision >= 0) {
    close(collision);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "freshperm");
  CHECK(fixture_open(&fixture, name) == 1);
  arm(FAULT_SHM_OPEN, EACCES);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor,
                              &channel) == MPMC_SHM_PERMISSION);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "freshwrite");
  CHECK(fixture_open(&fixture, name) == 1);
  arm(FAULT_PWRITE, EIO);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor, &channel) == MPMC_SHM_IO);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "freshreval");
  CHECK(fixture_open(&fixture, name) == 1);
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor, &channel) == MPMC_SHM_MISMATCH);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "fresheex");
  CHECK(fixture_open(&fixture, name) == 1);
  mpmc_shm_test_arm_shm_open_eexist(1);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor,
                              &channel) == MPMC_SHM_NAME_COLLISION);
  mpmc_shm_test_arm_shm_open_eexist(0);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "freshexp");
  CHECK(fixture_open(&fixture, name) == 1);
  arm_after(FAULT_SHM_OPEN, EACCES);
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor,
                              &channel) == MPMC_SHM_PERMISSION);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "freshinit");
  CHECK(fixture_open(&fixture, name) == 1);
  faults.cell_lock_free_value = 0;
  CHECK(mpmc_shm_create_fresh(fixture.dir_fd, fixture.live_fd, &fixture.names,
                              &fixture.layout, name, fixture.anchor.nonce,
                              &fixture.anchor,
                              &channel) == MPMC_SHM_UNSUPPORTED);
  faults.cell_lock_free_value = 1;
  fixture_close(&fixture);
}

static mpmc_shm_status attempt_once(internals_fixture *fixture,
                                    const char *name, int *shm_fd_out) {
  *shm_fd_out = create_named_shm(fixture->names.shm, 0);
  if (*shm_fd_out < 0) {
    return MPMC_SHM_IO;
  }
  mpmc_shm *channel = NULL;
  void *base = MAP_FAILED;
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  mpmc_shm_status status = mpmc_shm_create_attempt(
      *shm_fd_out, fixture->live_fd, &fixture->names, &fixture->layout, name,
      fixture->anchor.nonce, live_nonce, generation, &fixture->anchor, &base,
      &channel);
  if (channel != NULL) {
    mpmc_shm_close(channel);
  }
  return status;
}

static void test_initialize_object_edges(void) {
  mpmc_shm_layout layout;
  CHECK(mpmc_shm_compute_layout(2, TEST_SLOT_SIZE, &layout) == MPMC_SHM_OK);
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_A, anchor_nonce, sizeof(anchor_nonce));
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));
  const char name[] = "initialize";
  const size_t extent =
      (size_t)layout.total_bytes + (size_t)MPMC_SHM_HEADER_BYTES;
  void *storage = mmap(NULL, extent, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(storage != MAP_FAILED);
  if (storage == MAP_FAILED) {
    return;
  }
  uint8_t *base = storage;
  CHECK(mpmc_shm_initialize_object(base, &layout, name, anchor_nonce,
                                   live_nonce, generation) == MPMC_SHM_OK);
  /* A misaligned data queue fails the first in-place initializer. */
  layout.dataq_off = 1;
  CHECK(mpmc_shm_initialize_object(base, &layout, name, anchor_nonce,
                                   live_nonce,
                                   generation) == MPMC_SHM_UNSUPPORTED);
  /* The data queue initializes, then the misaligned free queue fails. */
  layout.dataq_off = 0;
  layout.freeq_off = 1;
  CHECK(mpmc_shm_initialize_object(base, &layout, name, anchor_nonce,
                                   live_nonce,
                                   generation) == MPMC_SHM_UNSUPPORTED);
  (void)munmap(storage, extent);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_create_attempt_edges(void) {
  char name[TEST_BUFFER_BYTES];
  internals_fixture fixture;
  int shm_fd = -1;

  mpmc_test_name(name, sizeof(name), "internals", "attresize");
  CHECK(fixture_open(&fixture, name) == 1);
  arm(FAULT_FTRUNCATE, EIO);
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_IO);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attreserve");
  CHECK(fixture_open(&fixture, name) == 1);
  mpmc_shm_test_arm_fallocate_failure(1);
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_NO_SPACE);
  mpmc_shm_test_arm_fallocate_failure(0);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attwitness");
  CHECK(fixture_open(&fixture, name) == 1);
  arm(FAULT_MMAP, ENOMEM);
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_IO);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attvalidate");
  CHECK(fixture_open(&fixture, name) == 1);
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_size = MPMC_SHM_HEADER_BYTES;
  faults.stat.st_uid = geteuid();
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat_remaining = 1;
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_CORRUPT);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attcommit");
  CHECK(fixture_open(&fixture, name) == 1);
  arm_after(FAULT_MMAP, ENOMEM);
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_IO);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attmap");
  CHECK(fixture_open(&fixture, name) == 1);
  faults.skip[FAULT_MMAP] = 2;
  faults.remaining[FAULT_MMAP] = 1;
  faults.error[FAULT_MMAP] = ENOMEM;
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_IO);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attinit");
  CHECK(fixture_open(&fixture, name) == 1);
  faults.cell_lock_free_value = 0;
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_UNSUPPORTED);
  faults.cell_lock_free_value = 1;
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attdata");
  CHECK(fixture_open(&fixture, name) == 1);
  mpmc_shm_test_data_fallocate_failure = 1;
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_NO_SPACE);
  mpmc_shm_test_data_fallocate_failure = 0;
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attok");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(attempt_once(&fixture, name, &shm_fd) == MPMC_SHM_OK);
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  fixture_close(&fixture);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_handle_validation_and_release(void) {
  mpmc_shm handle;
  zero_bytes(&handle, sizeof(handle));
  CHECK(mpmc_shm_handle_valid(NULL) == 0);
  CHECK(mpmc_shm_handle_valid(&handle) == 0);
  handle.magic = MPMC_SHM_HANDLE_MAGIC;
  CHECK(mpmc_shm_handle_valid(&handle) == 1);
  handle.magic = 0;

  mpmc_shm_handle_release(NULL);
  mpmc_shm *channel = calloc(1, sizeof(*channel));
  CHECK(channel != NULL);
  if (channel != NULL) {
    mpmc_shm_handle_release(channel);
  }
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    channel = calloc(1, sizeof(*channel));
    CHECK(channel != NULL);
    if (channel != NULL) {
      void *base = mmap(NULL, MPMC_SHM_HEADER_BYTES, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(base != MAP_FAILED);
      channel->base = base;
      channel->map_bytes = MPMC_SHM_HEADER_BYTES;
      channel->live_fd = descriptor;
      mpmc_shm_handle_release(channel);
      CHECK(fcntl(descriptor, F_GETFD) == -1);
    } else {
      close(descriptor);
    }
  }
  /* A non-null base with a zero extent must not unmap; a null base with a
   * nonzero extent must not unmap either, though both take the same guard. */
  channel = calloc(1, sizeof(*channel));
  CHECK(channel != NULL);
  if (channel != NULL) {
    channel->base = (uint8_t *)&handle;
    channel->map_bytes = 0;
    channel->live_fd = -1;
    mpmc_shm_handle_release(channel);
  }
  channel = calloc(1, sizeof(*channel));
  CHECK(channel != NULL);
  if (channel != NULL) {
    channel->base = NULL;
    channel->map_bytes = MPMC_SHM_HEADER_BYTES;
    channel->live_fd = -1;
    mpmc_shm_handle_release(channel);
  }
}

static void test_atfork_and_epoch_edges(void) {
  uint64_t before = mpmc_shm_current_epoch();
  CHECK(before != 0);
  mpmc_shm_atfork_child();
  CHECK(mpmc_shm_current_epoch() == before + 1U);
  CHECK(mpmc_shm_fork_epoch() != NULL);
  /* Exercise the registration seam directly so both arms are observable. */
  test_atfork_should_fail = 1;
  mpmc_shm_atfork_error = 0;
  mpmc_shm_register_atfork();
  CHECK(mpmc_shm_atfork_error != 0);
  CHECK(mpmc_shm_current_epoch() == 0);
  CHECK(mpmc_shm_fork_epoch() == NULL);
  test_atfork_should_fail = 0;
  mpmc_shm_register_atfork();
  CHECK(mpmc_shm_atfork_error == 0);
  CHECK(mpmc_shm_current_epoch() != 0);
}

static void test_create_nonce_edges(void) {
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  CHECK(mpmc_shm_create_nonces(generation, live_nonce) == 1);
  arm(FAULT_OPEN, EIO);
  CHECK(mpmc_shm_create_nonces(generation, live_nonce) == 0);
  arm_after(FAULT_OPEN, EIO);
  CHECK(mpmc_shm_create_nonces(generation, live_nonce) == 0);
  faults.read_zero_remaining = 1;
  CHECK(mpmc_shm_create_nonces(generation, live_nonce) == 0);
  faults.read_zero_remaining = 2;
  faults.skip[FAULT_READ] = 1;
  CHECK(mpmc_shm_create_nonces(generation, live_nonce) == 0);
  faults.read_zero_remaining = 0;
  faults.skip[FAULT_READ] = 0;
}

/* Build a named shared-memory object whose prefix, header, queues, and live
 * record all agree, so the reclaim and attach validators reach their later
 * guards.  The record is optional to model a creator that died before writing
 * its witness. */
static int fixture_object(internals_fixture *fixture, const char *name,
                          const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                          const uint8_t generation[MPMC_SHM_NONCE_BYTES],
                          int write_record, int *fd_out, uint8_t **base_out) {
  *fd_out = -1;
  *base_out = NULL;
  int descriptor =
      create_named_shm(fixture->names.shm, fixture->layout.total_bytes);
  if (descriptor < 0) {
    return 0;
  }
  void *base = mmap(NULL, (size_t)fixture->layout.total_bytes,
                    PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
  if (base == MAP_FAILED) {
    close(descriptor);
    return 0;
  }
  fill_valid_prefix((mpmc_shm_prefix *)base, name, fixture->anchor.nonce,
                    live_nonce, generation, &fixture->layout);
  if (mpmc_shm_initialize_object(base, &fixture->layout, name,
                                 fixture->anchor.nonce, live_nonce,
                                 generation) != MPMC_SHM_OK) {
    (void)munmap(base, (size_t)fixture->layout.total_bytes);
    close(descriptor);
    (void)shm_unlink(fixture->names.shm);
    return 0;
  }
  if (write_record != 0) {
    const live_record_fields fields = {MPMC_SHM_LIVE_CREATING,
                                       fixture->names.public_hash};
    if (!mpmc_shm_write_live_record(fixture->live_fd, live_nonce, fields)) {
      (void)munmap(base, (size_t)fixture->layout.total_bytes);
      close(descriptor);
      (void)shm_unlink(fixture->names.shm);
      return 0;
    }
  }
  *fd_out = descriptor;
  *base_out = base;
  return 1;
}

static void fixture_object_close(internals_fixture *fixture, int descriptor,
                                 uint8_t *base) {
  if (base != NULL) {
    (void)munmap(base, (size_t)fixture->layout.total_bytes);
  }
  if (descriptor >= 0) {
    close(descriptor);
  }
}

static void fixture_rewrite_record(internals_fixture *fixture,
                                   const uint8_t nonce[MPMC_SHM_NONCE_BYTES],
                                   uint64_t name_hash) {
  const live_record_fields fields = {MPMC_SHM_LIVE_CREATING, name_hash};
  CHECK(mpmc_shm_write_live_record(fixture->live_fd, nonce, fields) == 1);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_reclaim_validation_edges(void) {
  char name[TEST_BUFFER_BYTES];
  mpmc_test_name(name, sizeof(name), "internals", "reclaimval");
  internals_fixture fixture;
  CHECK(fixture_open(&fixture, name) == 1);
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  uint8_t other_nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));
  fill_bytes(TEST_PATTERN_E, other_nonce, sizeof(other_nonce));
  // NOLINTNEXTLINE(readability-identifier-length): descriptor shorthand used across the fixture helpers
  int fd = -1;
  uint8_t *base = NULL;
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 0, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  const reclaim_fds fds = {fixture.dir_fd, fd};
  mpmc_shm_prefix *prefix = (mpmc_shm_prefix *)base;
  mpmc_shm_header *header = (mpmc_shm_header *)(base + MPMC_SHM_HEADER_OFFSET);
  const mpmc_shm_header saved_header = *header;

  /* No complete witness: the bounded retry also fails closed. */
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, live_nonce, fixture.names.public_hash);
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_OK);

  prefix->magic = 0;
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_CORRUPT);
  prefix->magic = MPMC_SHM_PREFIX_MAGIC;
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, live_nonce,
                         fixture.names.public_hash ^ UINT64_C(1));
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, other_nonce, fixture.names.public_hash);
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, live_nonce, fixture.names.public_hash);

  /* A header that is not published is reclaimed on prefix authentication. */
  header->magic = 0;
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_OK);
  header->magic = MPMC_SHM_MAGIC ^ UINT64_C(1);
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_CORRUPT);
  *header = saved_header;
  header->version = MPMC_SHM_VERSION + 1U;
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_OK);
  *header = saved_header;
  header->abi = MPMC_SHM_ABI + 1U;
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_OK);
  *header = saved_header;
  header->name[0] ^= 1U;
  CHECK(mpmc_shm_reclaim_validate(base, fixture.layout.total_bytes, fds,
                                  fixture.live_fd, &fixture.names, name,
                                  fixture.anchor.nonce) == MPMC_SHM_CORRUPT);
  *header = saved_header;
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_reclaim_existing_edges(void) {
  char name[TEST_BUFFER_BYTES];
  mpmc_test_name(name, sizeof(name), "internals", "reclaimexist");
  internals_fixture fixture;
  CHECK(fixture_open(&fixture, name) == 1);
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));
  // NOLINTNEXTLINE(readability-identifier-length): descriptor shorthand used across the fixture helpers
  int fd = -1;
  uint8_t *base = NULL;
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  const reclaim_fds fds = {fixture.dir_fd, fd};
  arm(FAULT_MMAP, ENOMEM);
  CHECK(mpmc_shm_reclaim_existing(
            fds, fixture.layout.total_bytes, &fixture.names, &fixture.layout,
            name, fixture.anchor.nonce, fixture.live_fd) == MPMC_SHM_IO);
  /* The name no longer refers to the inspected inode. */
  CHECK(shm_unlink(fixture.names.shm) == 0);
  CHECK(mpmc_shm_reclaim_existing(
            fds, fixture.layout.total_bytes, &fixture.names, &fixture.layout,
            name, fixture.anchor.nonce, fixture.live_fd) == MPMC_SHM_MISMATCH);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "reclaimexistok");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  CHECK(mpmc_shm_reclaim_existing((reclaim_fds){fixture.dir_fd, fd},
                                  fixture.layout.total_bytes, &fixture.names,
                                  &fixture.layout, name, fixture.anchor.nonce,
                                  fixture.live_fd) == MPMC_SHM_OK);
  fixture_object_close(&fixture, fd, base);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  arm(FAULT_SHM_UNLINK, ENOENT);
  CHECK(mpmc_shm_reclaim_existing((reclaim_fds){fixture.dir_fd, fd},
                                  fixture.layout.total_bytes, &fixture.names,
                                  &fixture.layout, name, fixture.anchor.nonce,
                                  fixture.live_fd) == MPMC_SHM_OK);
  arm(FAULT_SHM_UNLINK, EACCES);
  CHECK(mpmc_shm_reclaim_existing((reclaim_fds){fixture.dir_fd, fd},
                                  fixture.layout.total_bytes, &fixture.names,
                                  &fixture.layout, name, fixture.anchor.nonce,
                                  fixture.live_fd) == MPMC_SHM_PERMISSION);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_attach_validation_edges(void) {
  char name[TEST_BUFFER_BYTES];
  mpmc_test_name(name, sizeof(name), "internals", "attachval");
  internals_fixture fixture;
  CHECK(fixture_open(&fixture, name) == 1);
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  uint8_t other_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t mismatch_nonce[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));
  fill_bytes(TEST_PATTERN_E, other_nonce, sizeof(other_nonce));
  fill_bytes(TEST_PATTERN_A, mismatch_nonce, sizeof(mismatch_nonce));
  // NOLINTNEXTLINE(readability-identifier-length): descriptor shorthand used across the fixture helpers
  int fd = -1;
  uint8_t *base = NULL;
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  const sidecar_fds side = {fixture.live_fd, fixture.dir_fd};
  uint8_t live_out[MPMC_SHM_NONCE_BYTES];
  uint8_t generation_out[MPMC_SHM_NONCE_BYTES];
  mpmc_shm_prefix *prefix = (mpmc_shm_prefix *)base;
  mpmc_shm_header *header = (mpmc_shm_header *)(base + MPMC_SHM_HEADER_OFFSET);
  const mpmc_shm_header saved_header = *header;
  mpmc_shm_layout wrong_layout = fixture.layout;
  wrong_layout.slots ^= 1U;

  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_OK);
  CHECK(memcmp(live_out, live_nonce, MPMC_SHM_NONCE_BYTES) == 0);
  CHECK(memcmp(generation_out, generation, MPMC_SHM_NONCE_BYTES) == 0);

  prefix->magic = 0;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_CORRUPT);
  prefix->magic = MPMC_SHM_PREFIX_MAGIC;

  CHECK(ftruncate(fixture.live_fd, 0) == 0);
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, live_nonce, fixture.names.public_hash);
  arm(FAULT_FSTAT, EIO);
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, live_nonce,
                         fixture.names.public_hash ^ UINT64_C(1));
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, other_nonce, fixture.names.public_hash);
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_MISMATCH);
  fixture_rewrite_record(&fixture, live_nonce, fixture.names.public_hash);

  header->magic = 0;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_BUSY);
  header->magic = MPMC_SHM_MAGIC ^ UINT64_C(1);
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_CORRUPT);
  *header = saved_header;
  header->version = MPMC_SHM_VERSION + 1U;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_VERSION_MISMATCH);
  *header = saved_header;
  header->abi = MPMC_SHM_ABI + 1U;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_VERSION_MISMATCH);
  *header = saved_header;
  header->kernel_abi = mpmc_shm_kernel_abi() + 1U;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_VERSION_MISMATCH);
  *header = saved_header;
  header->kernel_abi64 = mpmc_shm_kernel_abi64() + 1U;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_VERSION_MISMATCH);
  *header = saved_header;
  header->mode_flags = 1U;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_VERSION_MISMATCH);
  *header = saved_header;
  header->atomic_abi = 0;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_VERSION_MISMATCH);
  *header = saved_header;
  header->name[0] ^= 1U;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_CORRUPT);
  *header = saved_header;
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &wrong_layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 mismatch_nonce, live_out,
                                 generation_out) == MPMC_SHM_MISMATCH);
  __atomic_store_n(&header->removed, UINT64_C(1), __ATOMIC_RELEASE);
  CHECK(mpmc_shm_attach_validate(base, fixture.layout.total_bytes, side,
                                 &fixture.names, &fixture.layout, name,
                                 fixture.anchor.nonce, live_out,
                                 generation_out) == MPMC_SHM_BUSY);
  __atomic_store_n(&header->removed, UINT64_C(0), __ATOMIC_RELEASE);

  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);
}

static mpmc_shm_status attach_once(internals_fixture *fixture, const char *name,
                                   mpmc_shm **out) {
  *out = NULL;
  return mpmc_shm_attach_holders(fixture->dir_fd, fixture->live_fd,
                                 &fixture->names, &fixture->layout, name,
                                 fixture->anchor.nonce, &fixture->anchor, out);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_attach_holders_edges(void) {
  char name[TEST_BUFFER_BYTES];
  internals_fixture fixture;
  mpmc_shm *channel = NULL;
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));

  mpmc_test_name(name, sizeof(name), "internals", "attachabsent");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_BUSY);
  arm(FAULT_SHM_OPEN, EACCES);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_PERMISSION);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachstat");
  CHECK(fixture_open(&fixture, name) == 1);
  int raw = create_named_shm(fixture.names.shm, fixture.layout.total_bytes);
  CHECK(raw >= 0);
  arm(FAULT_FSTAT, EIO);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_IO);
  if (raw >= 0) {
    close(raw);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachshort");
  CHECK(fixture_open(&fixture, name) == 1);
  raw = create_named_shm(fixture.names.shm, MPMC_SHM_PREFIX_BYTES);
  CHECK(raw >= 0);
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_size = MPMC_SHM_PREFIX_BYTES;
  faults.stat.st_uid = geteuid();
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat_remaining = 1;
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_CORRUPT);
  if (raw >= 0) {
    close(raw);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachhdr");
  CHECK(fixture_open(&fixture, name) == 1);
  // NOLINTNEXTLINE(readability-identifier-length): descriptor shorthand used across the fixture helpers
  int fd = -1;
  uint8_t *base = NULL;
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  arm(FAULT_MMAP, ENOMEM);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_IO);
  /* An unpublished header is a retryable busy state. */
  mpmc_shm_header *header = (mpmc_shm_header *)(base + MPMC_SHM_HEADER_OFFSET);
  header->magic = 0;
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_BUSY);
  header->magic = MPMC_SHM_MAGIC;
  /* The header page maps, the payload mapping fails. */
  faults.skip[FAULT_MMAP] = 1;
  faults.remaining[FAULT_MMAP] = 1;
  faults.error[FAULT_MMAP] = ENOMEM;
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_IO);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachqueues");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  zero_bytes(base + fixture.layout.dataq_off, MPMC_HEADER_BYTES);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_CORRUPT);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachlock");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  int blocker = mpmc_shm_open_sidecar(fixture.dir_fd, fixture.names.live);
  CHECK(blocker >= 0);
  if (blocker >= 0) {
    CHECK(flock(blocker, LOCK_EX) == 0);
    CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_BUSY);
    CHECK(flock(blocker, LOCK_UN) == 0);
    close(blocker);
  }
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachlockerr");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  arm(FAULT_FLOCK, EIO);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_IO);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachreval");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  faults.skip[FAULT_FSTAT] = 2;
  faults.remaining[FAULT_FSTAT] = 1;
  faults.error[FAULT_FSTAT] = EIO;
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_MISMATCH);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachrenamed");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  arm_after(FAULT_SHM_OPEN, ENOENT);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_MISMATCH);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachcalloc");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  arm(FAULT_CALLOC, ENOMEM);
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_IO);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachfstat");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  faults.skip[FAULT_FSTAT] = TEST_FSTAT_SKIP_LIVE;
  faults.remaining[FAULT_FSTAT] = 1;
  faults.error[FAULT_FSTAT] = EIO;
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_IO);
  faults.skip[FAULT_FSTAT] = TEST_FSTAT_SKIP_SHM;
  faults.remaining[FAULT_FSTAT] = 1;
  faults.error[FAULT_FSTAT] = EIO;
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_IO);
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "attachok");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  CHECK(attach_once(&fixture, name, &channel) == MPMC_SHM_OK);
  CHECK(channel != NULL);
  if (channel != NULL) {
    fixture.live_fd = -1;
    mpmc_shm_close(channel);
  }
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);
}

static mpmc_shm_status create_or_reclaim_once(internals_fixture *fixture,
                                              const char *name,
                                              mpmc_shm **out) {
  *out = NULL;
  return mpmc_shm_create_or_reclaim(
      fixture->dir_fd, fixture->live_fd, &fixture->names, &fixture->layout,
      name, fixture->anchor.nonce, &fixture->anchor, out);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one flat table of independent guard cases; splitting it would obscure the coverage map
static void test_create_or_reclaim_edges(void) {
  char name[TEST_BUFFER_BYTES];
  internals_fixture fixture;
  mpmc_shm *channel = NULL;
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  fill_bytes(TEST_PATTERN_B, live_nonce, sizeof(live_nonce));
  fill_bytes(TEST_PATTERN_C, generation, sizeof(generation));

  mpmc_test_name(name, sizeof(name), "internals", "corcreate");
  CHECK(fixture_open(&fixture, name) == 1);
  CHECK(create_or_reclaim_once(&fixture, name, &channel) == MPMC_SHM_OK);
  CHECK(channel != NULL);
  if (channel != NULL) {
    fixture.live_fd = -1;
    mpmc_shm_close(channel);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "corperm");
  CHECK(fixture_open(&fixture, name) == 1);
  arm(FAULT_SHM_OPEN, EACCES);
  CHECK(create_or_reclaim_once(&fixture, name, &channel) ==
        MPMC_SHM_PERMISSION);
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "corstat");
  CHECK(fixture_open(&fixture, name) == 1);
  int raw = create_named_shm(fixture.names.shm, fixture.layout.total_bytes);
  CHECK(raw >= 0);
  arm(FAULT_FSTAT, EIO);
  CHECK(create_or_reclaim_once(&fixture, name, &channel) == MPMC_SHM_IO);
  if (raw >= 0) {
    close(raw);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "corshort");
  CHECK(fixture_open(&fixture, name) == 1);
  raw = create_named_shm(fixture.names.shm, MPMC_SHM_PREFIX_BYTES);
  CHECK(raw >= 0);
  zero_bytes(&faults.stat, sizeof(faults.stat));
  faults.stat.st_size = MPMC_SHM_PREFIX_BYTES;
  faults.stat.st_uid = geteuid();
  faults.stat.st_mode = S_IFREG | TEST_MODE_FILE_PRIVATE;
  faults.stat_remaining = 1;
  CHECK(create_or_reclaim_once(&fixture, name, &channel) == MPMC_SHM_CORRUPT);
  if (raw >= 0) {
    close(raw);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "corinvalid");
  CHECK(fixture_open(&fixture, name) == 1);
  raw = create_named_shm(fixture.names.shm, fixture.layout.total_bytes);
  CHECK(raw >= 0);
  CHECK(create_or_reclaim_once(&fixture, name, &channel) == MPMC_SHM_CORRUPT);
  if (raw >= 0) {
    close(raw);
  }
  fixture_close(&fixture);

  mpmc_test_name(name, sizeof(name), "internals", "correclaim");
  CHECK(fixture_open(&fixture, name) == 1);
  // NOLINTNEXTLINE(readability-identifier-length): descriptor shorthand used across the fixture helpers
  int fd = -1;
  uint8_t *base = NULL;
  CHECK(fixture_object(&fixture, name, live_nonce, generation, 1, &fd, &base) ==
        1);
  if (base == NULL) {
    fixture_close(&fixture);
    return;
  }
  CHECK(create_or_reclaim_once(&fixture, name, &channel) == MPMC_SHM_OK);
  CHECK(channel != NULL);
  if (channel != NULL) {
    fixture.live_fd = -1;
    mpmc_shm_close(channel);
  }
  fixture_object_close(&fixture, fd, base);
  fixture_close(&fixture);
}

int main(void) {
  reset_faults();
  test_path_helpers();
  test_status_from_errno();
  test_checked_arithmetic();
  test_sleep_and_clock();
  test_random_bytes_failures();
  test_private_metadata();
  test_filesystem_failure();
  test_exact_io_failures();
  test_try_lock_outcomes();
  test_lock_timeout_outcomes();
  test_name_validation();
  test_layout_edge_cases();
  test_validate_config_edges();
  test_live_and_recovery_validation();
  test_recovery_witness_write_failure();
  test_atomic_backend_class();
  test_fd_helpers();
  test_home_directory();
  test_anchor_root_override();
  test_anchor_dir_path_edges();
  test_build_names_edges();
  test_namespace_discriminator_edges();
  test_open_sidecar_edges();
  test_revalidate_sidecar_edges();
  test_open_anchor_dir_edges();
  test_anchor_open_dir_edges();
  test_anchor_open_locked_edges();
  test_anchor_read_nonce_edges();
  test_anchor_resolve_edges();
  test_revalidate_anchor_edges();
  test_live_record_helpers();
  test_validate_shm_fd_edges();
  test_open_existing_cloexec_failure();
  test_format_failure_edges();
  test_close_last_object();
  test_close_invalid_handles();
  test_close_open_dir_edges();
  test_close_open_lock_edges();
  test_close_live_identity_edges();
  test_close_read_object_name_edges();
  test_close_object_matches_edges();
  test_close_object_missing_sizes();
  test_close_last_object_edges();
  test_last_close_attempt_edges();
  test_remove_public_paths();
  test_remove_revalidate_edges();
  test_remove_validate_edges();
  test_remove_act_edges();
  test_recover_validate_fd_edges();
  test_recover_lock_and_record_edges();
  test_recover_object_edges();
  test_recover_public_paths();
  test_prefix_validation_edges();
  test_prefix_identity_and_header_matching();
  test_queue_validation_edges();
  test_shm_fd_still_named_edges();
  test_create_exclusive_edges();
  test_create_probe_resize_validate_commit();
  test_handle_validation_and_release();
  test_atfork_and_epoch_edges();
  test_create_nonce_edges();
  test_connect_create_attach_lifecycle();
  test_connect_reclaim_crash();
  test_create_handle_edges();
  test_create_rollback_edges();
  test_create_fresh_edges();
  test_initialize_object_edges();
  test_create_attempt_edges();
  test_reclaim_validation_edges();
  test_reclaim_existing_edges();
  test_attach_validation_edges();
  test_attach_holders_edges();
  test_create_or_reclaim_edges();
  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): fixed-format diagnostic to stderr; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm internals failure(s)\n", failures);
    return 1;
  }
  puts("shm_internals: ok");
  return 0;
}
