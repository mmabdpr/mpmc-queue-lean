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

#include "test_util.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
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
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/sysctl.h>
#else
#include <sys/vfs.h>
#endif

/*
 * This translation unit is a fault-injection harness: mutable process state,
 * literal fault values, POSIX short parameter names, and long linear test
 * tables are intentional.  Production code keeps the normal style gates; the
 * analyzer-gate checks (including misc-include-cleaner) are not disabled here.
 */
// NOLINTBEGIN(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables,concurrency-mt-unsafe,hicpp-signed-bitwise,clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling,readability-identifier-length,readability-function-cognitive-complexity,bugprone-easily-swappable-parameters,cppcoreguidelines-init-variables,google-readability-casting,clang-analyzer-optin.core.EnumCastOutOfRange)

/* Forward declarations of the interposed libc entry points.  The headers are
 * all included above so the implementation translation unit can be included
 * with the interposition macros active without redeclaring libc symbols. */
int test_open(const char *path, int flags, ...);
int test_openat(int dir_fd, const char *path, int flags, ...);
int test_close(int fd);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
ssize_t test_read(int fd, void *buf, size_t count);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to off_t
ssize_t test_pread(int fd, void *buf, size_t count, off_t offset);
ssize_t test_pwrite(int fd, const void *buf, size_t count, off_t offset);
int test_fstat(int fd, struct stat *metadata);
int test_fstatat(int dir_fd, const char *path, struct stat *metadata, int flags);
int test_stat(const char *path, struct stat *metadata);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to mode_t
int test_mkdir(const char *path, mode_t mode);
int test_ftruncate(int fd, off_t length);
int test_fsync(int fd);
int test_flock(int fd, int operation);
void *test_mmap(void *address, size_t length, int protection, int flags,
                int fd, off_t offset);
void *test_malloc(size_t size);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to uid_t
int test_getpwuid_r(uid_t uid, struct passwd *entry, char *buf, size_t buflen,
                    struct passwd **result);
long test_sysconf(int name);
int test_fstatfs(int fd, struct statfs *status);
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK and glibc header models do not map <time.h> to clockid_t
int test_clock_gettime(clockid_t clock_id, struct timespec *value);
int test_shm_open(const char *name, int flags, mode_t mode);
int test_fcntl(int fd, int command, ...);
int test_snprintf(char *buf, size_t cap, const char *format, ...);
#if defined(__APPLE__)
int test_sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                      void *newp, size_t newlen);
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
/* macOS <stdio.h> defines snprintf as a fortified macro; replace it so the
 * implementation translation unit reaches the fault-injecting wrapper. */
#undef snprintf
#define snprintf test_snprintf
#if defined(__APPLE__)
#define sysctlbyname test_sysctlbyname
#endif

static int test_cell_lock_free(void);
#define MPMC_TEST_CELL_LOCK_FREE test_cell_lock_free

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
#undef snprintf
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
  FAULT_SNPRINTF,
  FAULT_COUNT
};

enum { FAULT_QUEUE_SLOTS = 8 };

static int fault_remaining[FAULT_COUNT];
static int fault_errno[FAULT_COUNT];
static int fault_skip[FAULT_COUNT];
static int fault_value[FAULT_COUNT];
static int fake_read_zero_remaining;
static int fake_pread_remaining;
static const uint8_t *fake_pread_bytes;
static size_t fake_pread_size;

static struct stat fake_stat;
static int fake_stat_remaining;
static struct stat fake_stat_sequence[2];
static int fake_stat_sequence_remaining;
static struct stat fake_fstatat;
static int fake_fstatat_remaining;
static struct stat fake_path_stat;
static int fake_path_stat_remaining;
static struct statfs fake_statfs;
static int fake_statfs_remaining;
static int fake_statfs_skip;
static struct passwd fake_password;
static int fake_password_remaining;
static int fake_password_empty;
static int fake_password_result_null;
static int fake_password_dir_null;
static int fake_sysconf;
static int fake_sysconf_remaining;
static int fake_sysctl_zero_length_remaining;
static long fake_clock_ms;
static int fake_clock_remaining;
static int fake_clock_step;
static int fcntl_fail_command;
static int fake_snprintf_skip;
static int fake_snprintf_result;

static int take_fault(int index) {
  if (fault_remaining[index] <= 0) {
    return 0;
  }
  if (fault_skip[index] > 0) {
    --fault_skip[index];
    return 0;
  }
  --fault_remaining[index];
  errno = fault_errno[index];
  return 1;
}

static void reset_faults(void) {
  for (size_t i = 0; i < FAULT_COUNT; ++i) {
    fault_remaining[i] = 0;
    fault_errno[i] = 0;
    fault_skip[i] = 0;
    fault_value[i] = 0;
  }
  fake_read_zero_remaining = 0;
  fake_pread_remaining = 0;
  fake_pread_bytes = NULL;
  fake_pread_size = 0;
  fake_stat_remaining = 0;
  fake_stat_sequence_remaining = 0;
  fake_fstatat_remaining = 0;
  fake_path_stat_remaining = 0;
  fake_statfs_remaining = 0;
  fake_statfs_skip = 0;
  fake_password_remaining = 0;
  fake_password_empty = 0;
  fake_password_result_null = 0;
  fake_password_dir_null = 0;
  fake_sysconf = 0;
  fake_sysconf_remaining = 0;
  fake_sysctl_zero_length_remaining = 0;
  fake_clock_ms = 0;
  fake_clock_remaining = 0;
  fake_clock_step = 0;
  fcntl_fail_command = -1;
  fake_snprintf_skip = 0;
  fake_snprintf_result = 0;
}

static void arm(int index, int remaining, int error) {
  fault_remaining[index] = remaining;
  fault_errno[index] = error;
  fault_skip[index] = 0;
}

static void arm_after(int index, int skip, int remaining, int error) {
  fault_remaining[index] = remaining;
  fault_errno[index] = error;
  fault_skip[index] = skip;
}

int test_open(const char *path, int flags, ...) {
  if (take_fault(FAULT_OPEN)) {
    return -1;
  }
  mode_t mode = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_CREAT
  if ((flags & O_CREAT) != 0) {
    va_list args;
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
  if ((flags & O_CREAT) != 0) {
    va_list args;
    va_start(args, flags);
    mode = (mode_t)va_arg(args, int);
    va_end(args);
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to openat
  return openat(dir_fd, path, flags, mode);
}

int test_close(int fd) { return close(fd); }

ssize_t test_read(int fd, void *buf, size_t count) {
  if (fake_read_zero_remaining > 0) {
    --fake_read_zero_remaining;
    memset(buf, 0, count);
    return (ssize_t)count;
  }
  if (take_fault(FAULT_READ)) {
    return fault_errno[FAULT_READ] == 0 ? 0 : -1;
  }
  return read(fd, buf, count);
}

ssize_t test_pread(int fd, void *buf, size_t count, off_t offset) {
  if (fake_pread_remaining > 0) {
    --fake_pread_remaining;
    size_t copied = count < fake_pread_size ? count : fake_pread_size;
    memcpy(buf, fake_pread_bytes, copied);
    return (ssize_t)copied;
  }
  if (take_fault(FAULT_PREAD)) {
    return fault_errno[FAULT_PREAD] == 0 ? 0 : -1;
  }
  return pread(fd, buf, count, offset);
}

ssize_t test_pwrite(int fd, const void *buf, size_t count, off_t offset) {
  if (take_fault(FAULT_PWRITE)) {
    return fault_errno[FAULT_PWRITE] == 0 ? 0 : -1;
  }
  return pwrite(fd, buf, count, offset);
}

int test_fstat(int fd, struct stat *metadata) {
  if (take_fault(FAULT_FSTAT)) {
    return -1;
  }
  if (fake_stat_sequence_remaining > 0) {
    int index = 2 - fake_stat_sequence_remaining;
    --fake_stat_sequence_remaining;
    *metadata = fake_stat_sequence[index];
    return 0;
  }
  if (fake_stat_remaining > 0) {
    --fake_stat_remaining;
    *metadata = fake_stat;
    return 0;
  }
  return fstat(fd, metadata);
}

int test_fstatat(int dir_fd, const char *path, struct stat *metadata,
                 int flags) {
  if (take_fault(FAULT_FSTATAT)) {
    return -1;
  }
  if (fake_fstatat_remaining > 0) {
    --fake_fstatat_remaining;
    *metadata = fake_fstatat;
    return 0;
  }
  return fstatat(dir_fd, path, metadata, flags);
}

int test_stat(const char *path, struct stat *metadata) {
  if (take_fault(FAULT_STAT)) {
    return -1;
  }
  if (fake_path_stat_remaining > 0) {
    --fake_path_stat_remaining;
    *metadata = fake_path_stat;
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

int test_ftruncate(int fd, off_t length) {
  if (take_fault(FAULT_FTRUNCATE)) {
    return -1;
  }
  return ftruncate(fd, length);
}

int test_fsync(int fd) {
  if (take_fault(FAULT_FSYNC)) {
    return -1;
  }
  return fsync(fd);
}

int test_flock(int fd, int operation) {
  if (take_fault(FAULT_FLOCK)) {
    return -1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to flock
  return flock(fd, operation);
}

void *test_mmap(void *address, size_t length, int protection, int flags,
                int fd, off_t offset) {
  if (take_fault(FAULT_MMAP)) {
    return MAP_FAILED;
  }
  return mmap(address, length, protection, flags, fd, offset);
}

void *test_malloc(size_t size) {
  if (take_fault(FAULT_MALLOC)) {
    return NULL;
  }
  return malloc(size);
}

int test_getpwuid_r(uid_t uid, struct passwd *entry, char *buf, size_t buflen,
                    struct passwd **result) {
  if (take_fault(FAULT_GETPWUID)) {
    return fault_errno[FAULT_GETPWUID];
  }
  if (fake_password_remaining > 0) {
    --fake_password_remaining;
    if (fake_password_result_null != 0) {
      *result = NULL;
      return 0;
    }
    if (fake_password_empty != 0) {
      fake_password.pw_dir = (char *)"";
    } else if (fake_password_dir_null != 0) {
      fake_password.pw_dir = NULL;
    }
    *result = &fake_password;
    return 0;
  }
  return getpwuid_r(uid, entry, buf, buflen, result);
}

long test_sysconf(int name) {
  if (fake_sysconf_remaining > 0) {
    --fake_sysconf_remaining;
    return (long)fake_sysconf;
  }
  return sysconf(name);
}

int test_fstatfs(int fd, struct statfs *status) {
  if (take_fault(FAULT_FSTATFS)) {
    return -1;
  }
  if (fake_statfs_skip > 0) {
    --fake_statfs_skip;
    return fstatfs(fd, status);
  }
  if (fake_statfs_remaining > 0) {
    --fake_statfs_remaining;
    *status = fake_statfs;
    return 0;
  }
  return fstatfs(fd, status);
}

int test_clock_gettime(clockid_t clock_id, struct timespec *value) {
  if (take_fault(FAULT_CLOCK)) {
    return -1;
  }
  if (fake_clock_remaining > 0) {
    --fake_clock_remaining;
    value->tv_sec = (time_t)(fake_clock_ms / 1000);
    value->tv_nsec = (long)(fake_clock_ms % 1000) * 1000000L;
    fake_clock_ms += fake_clock_step;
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

int test_snprintf(char *buf, size_t cap, const char *format, ...) {
  if (fake_snprintf_skip > 0) {
    --fake_snprintf_skip;
  } else if (take_fault(FAULT_SNPRINTF)) {
    return fake_snprintf_result;
  }
  va_list args;
  va_start(args, format);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
  // The interposer forwards the caller's format to the real formatter; the
  // calling translation unit still gets full literal-format checking.
  int result = vsnprintf(buf, cap, format, args);
#pragma clang diagnostic pop
  va_end(args);
  return result;
}

int test_fcntl(int fd, int command, ...) {
  int argument = 0;
  va_list args;
  va_start(args, command);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to F_SETFD/F_SETFL/F_DUPFD
  if (command == F_SETFD || command == F_SETFL || command == F_DUPFD) {
    argument = va_arg(args, int);
  }
  va_end(args);
  if ((fcntl_fail_command < 0 || fcntl_fail_command == command) &&
      take_fault(FAULT_FCNTL)) {
    return -1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to fcntl
  return fcntl(fd, command, argument);
}

#if defined(__APPLE__)
int test_sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                      void *newp, size_t newlen) {
  if (take_fault(FAULT_SYSCONF)) {
    return -1;
  }
  if (fake_sysctl_zero_length_remaining > 0) {
    --fake_sysctl_zero_length_remaining;
    if (oldp == NULL && oldlenp != NULL) {
      *oldlenp = 0;
    }
    return 0;
  }
  return sysctlbyname(name, oldp, oldlenp, newp, newlen);
}
#endif

static int test_cell_lock_free_value = 1;

static int test_cell_lock_free(void) { return test_cell_lock_free_value; }

#define CHECK_STATUS_FROM_ERRNO(error, expected)                                \
  do {                                                                          \
    CHECK(mpmc_shm_status_from_errno(error) == (expected));                     \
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
  mpmc_shm_sleep_ms(1001);
  CHECK(mpmc_shm_now_ms() != 0);
  arm(FAULT_CLOCK, 1, EINVAL);
  CHECK(mpmc_shm_now_ms() == 0);
}

static void test_random_bytes_failures(void) {
  uint8_t bytes[16];
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 1);
  CHECK(mpmc_shm_random_bytes(bytes, 0) == 1);
  arm(FAULT_OPEN, 1, EACCES);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 0);
  arm(FAULT_READ, 1, EINTR);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 1);
  arm(FAULT_READ, 1, EIO);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 0);
  arm(FAULT_READ, 1, 0);
  CHECK(mpmc_shm_random_bytes(bytes, sizeof(bytes)) == 0);
}

static void test_private_metadata(void) {
  struct stat metadata;
  memset(&metadata, 0, sizeof(metadata));
  metadata.st_uid = geteuid();
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/stat.h> to S_IFDIR
  metadata.st_mode = S_IFDIR | 0700;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 1);
  metadata.st_mode = S_IFDIR | 0755;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/stat.h> to S_IFREG
  metadata.st_mode = S_IFREG | 0700;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
  metadata.st_mode = S_IFDIR | 0000;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
  metadata.st_mode = S_IFDIR | 0700;
  metadata.st_uid = geteuid() + 1;
  CHECK(mpmc_shm_dir_is_private(&metadata) == 0);
  metadata.st_uid = geteuid();

  memset(&metadata, 0, sizeof(metadata));
  metadata.st_uid = geteuid();
  metadata.st_nlink = 1;
  metadata.st_mode = S_IFREG | 0600;
  CHECK(mpmc_shm_file_is_private(&metadata) == 1);
  metadata.st_nlink = 2;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_nlink = 1;
  metadata.st_mode = S_IFREG | 0644;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_mode = S_IFDIR | 0600;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_mode = S_IFREG | 0400;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
  metadata.st_mode = S_IFREG | 0600;
  metadata.st_uid = geteuid() + 1;
  CHECK(mpmc_shm_file_is_private(&metadata) == 0);
}

static void test_filesystem_failure(void) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_RDONLY
  int descriptor = open("/dev/null", O_RDONLY);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_filesystem_is_local(descriptor) == 1);
  arm(FAULT_FSTATFS, 1, EIO);
  CHECK(mpmc_shm_filesystem_is_local(descriptor) == 0);
  fake_statfs.f_flags = 0;
  fake_statfs_remaining = 1;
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

static void test_exact_io_failures(void) {
  uint8_t buffer[8] = {0};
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
  arm(FAULT_PREAD, 1, EINTR);
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, sizeof(buffer), 0) == 1);
  arm(FAULT_PREAD, 1, EIO);
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, sizeof(buffer), 0) == 0);
  arm(FAULT_PREAD, 1, 0);
  CHECK(mpmc_shm_read_exact_at(descriptor, buffer, sizeof(buffer), 0) == 0);
  arm(FAULT_PWRITE, 1, EINTR);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, sizeof(buffer), 0) == 1);
  arm(FAULT_PWRITE, 1, EIO);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, sizeof(buffer), 0) == 0);
  arm(FAULT_PWRITE, 1, 0);
  CHECK(mpmc_shm_write_exact_at(descriptor, buffer, sizeof(buffer), 0) == 0);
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
  arm(FAULT_FLOCK, 1, EINTR);
  CHECK(mpmc_shm_try_lock_exclusive(descriptor) == 0);
  arm(FAULT_FLOCK, 1, EWOULDBLOCK);
  CHECK(mpmc_shm_try_lock_exclusive(descriptor) == -EWOULDBLOCK);
  arm(FAULT_FLOCK, 1, EBADF);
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
  arm(FAULT_FLOCK, 1, EWOULDBLOCK);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 0}) ==
        -ETIMEDOUT);
  arm(FAULT_FLOCK, 1, EBADF);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 0}) ==
        -EBADF);
  arm(FAULT_FLOCK, 1, EINTR);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 0}) ==
        -ETIMEDOUT);
  arm(FAULT_FLOCK, 1, EINTR);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 1000}) == 0);
  arm(FAULT_FLOCK, 1, EWOULDBLOCK);
  CHECK(mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, 1000}) == 0);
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
  memset(&config, 0, sizeof(config));
  config.size = 0;
  CHECK(mpmc_shm_validate_config(&config, &layout) ==
        MPMC_SHM_INVALID_CONFIG);
  config.size = (uint32_t)sizeof(config);
  config.peers = MPMC_SHM_PEERS_NONE;
  CHECK(mpmc_shm_validate_config(&config, &layout) ==
        MPMC_SHM_TRUST_NOT_DECLARED);
  config.peers = (mpmc_shm_peers)99;
  CHECK(mpmc_shm_validate_config(&config, &layout) ==
        MPMC_SHM_INVALID_CONFIG);
  config.peers = MPMC_SHM_PEERS_SAME_UID;
  config.slots = 2;
  config.slot_size = 64;
  CHECK(mpmc_shm_validate_config(&config, &layout) == MPMC_SHM_OK);
  CHECK(mpmc_shm_validate_config(NULL, &layout) == MPMC_SHM_INVALID_CONFIG);
}

static void test_live_and_recovery_validation(void) {
  mpmc_shm_live_record record;
  memset(&record, 0, sizeof(record));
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
  mpmc_shm_recovery_witness_set(&witness, live_nonce, anchor_nonce, 7);
  CHECK(mpmc_shm_recovery_witness_valid(&witness) == 1);
  witness.version = 0;
  CHECK(mpmc_shm_recovery_witness_valid(&witness) == 0);
  witness.version = MPMC_SHM_RECOVERY_VERSION;
  witness.checksum ^= 1;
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
  arm(FAULT_MMAP, 1, ENOMEM);
  CHECK(mpmc_shm_write_recovery_witness(descriptor, live_nonce, anchor_nonce,
                                        7) == 0);
  close(descriptor);
}

static void test_atomic_backend_class(void) {
  test_cell_lock_free_value = 0;
  CHECK(mpmc_shm_atomic_backend_class() ==
        MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE);
  test_cell_lock_free_value = 1;
  CHECK(mpmc_shm_atomic_backend_class() !=
        MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE);
}

static void test_fd_helpers(void) {
  uint64_t size = 0;
  CHECK(mpmc_shm_validate_shm_fd(-1, &size) == MPMC_SHM_IO);
  int descriptor = open("/dev/null", O_RDONLY);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_PERMISSION);
  close(descriptor);

  descriptor = open("/dev/null", O_RDWR);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_map(descriptor, 0) == MAP_FAILED);
  CHECK(mpmc_shm_map(descriptor, UINT64_MAX) == MAP_FAILED);
  CHECK(mpmc_shm_set_cloexec(descriptor) == 1);
  CHECK(mpmc_shm_set_cloexec(-1) == 0);
  arm(FAULT_FCNTL, 1, EBADF);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to F_GETFD
  fcntl_fail_command = F_GETFD;
  CHECK(mpmc_shm_set_cloexec(descriptor) == 0);
  arm(FAULT_FCNTL, 1, EBADF);
  fcntl_fail_command = F_SETFD;
  CHECK(mpmc_shm_set_cloexec(descriptor) == 0);
  CHECK(mpmc_shm_shm_fd_still_named(-1, "/none") == 0);
  CHECK(mpmc_shm_open_existing("") == -1);
  close(descriptor);
}

static void test_home_directory(void) {
  char path[MPMC_SHM_PATH_MAX] = {0};
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 1);
  CHECK(path[0] == '/');
  CHECK(mpmc_shm_home_directory(path, 0) == 0);
  fake_sysconf = 1;
  fake_sysconf_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 1);
  arm(FAULT_MALLOC, 1, ENOMEM);
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  arm(FAULT_GETPWUID, 1, EIO);
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  arm(FAULT_GETPWUID, 1, ERANGE);
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 1);
  fake_sysconf = (1 << (MPMC_SHM_MAP_MAX_SHIFT + 1));
  fake_sysconf_remaining = 1;
  arm(FAULT_GETPWUID, 1, ERANGE);
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  fake_sysconf = MPMC_SHM_MIN_MAP_BYTES;
  fake_sysconf_remaining = 1;
  arm(FAULT_GETPWUID, MPMC_SHM_MAP_RETRIES, ERANGE);
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  fake_password.pw_dir = (char *)"";
  fake_password_empty = 1;
  fake_password_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  fake_password_empty = 0;
  fake_password_result_null = 1;
  fake_password_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  fake_password_result_null = 0;
  fake_password_dir_null = 1;
  fake_password_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 0);
  fake_password_dir_null = 0;
  fake_sysconf = -1;
  fake_sysconf_remaining = 1;
  CHECK(mpmc_shm_home_directory(path, sizeof(path)) == 1);
}

static void test_anchor_root_override(void) {
  char out[64] = {0};
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to unsetenv
  unsetenv("MPMC_SHM_TEST_ANCHOR_DIR");
  unsetenv("TEST_TMPDIR");
  CHECK(mpmc_shm_test_anchor_root(out, sizeof(out)) == 0);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to setenv
  setenv("TEST_TMPDIR", "/tmp/x", 1);
  CHECK(mpmc_shm_test_anchor_root(out, sizeof(out)) == 1);
  CHECK(strcmp(out, "/tmp/x/mpmc-anchor") == 0);
  CHECK(mpmc_shm_test_anchor_root(out, 4) == -1);
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "relative", 1);
  CHECK(mpmc_shm_test_anchor_root(out, sizeof(out)) == -1);
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "/abs", 1);
  CHECK(mpmc_shm_test_anchor_root(out, sizeof(out)) == 1);
  CHECK(strcmp(out, "/abs") == 0);
  CHECK(mpmc_shm_test_anchor_root(out, 4) == -1);
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "", 1);
  setenv("TEST_TMPDIR", "", 1);
  CHECK(mpmc_shm_test_anchor_root(out, sizeof(out)) == 0);
  unsetenv("MPMC_SHM_TEST_ANCHOR_DIR");
  unsetenv("TEST_TMPDIR");
}

static void test_anchor_dir_path_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  unsetenv("MPMC_SHM_TEST_ANCHOR_DIR");
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_OK);
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "relative", 1);
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_IO);
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "/tmp/mpmc-anchor-abs", 1);
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_OK);
  unsetenv("MPMC_SHM_TEST_ANCHOR_DIR");
  CHECK(mpmc_shm_anchor_dir_path(dir, 4) == MPMC_SHM_IO);
  arm(FAULT_MALLOC, 1, ENOMEM);
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_IO);
}

static void test_build_names_edges(void) {
  mpmc_shm_anchor_info info;
  mpmc_shm_names names;
  memset(&info, 0, sizeof(info));
  memset(&names, 0, sizeof(names));
  (void)snprintf(info.anchor_path, sizeof(info.anchor_path), "%s",
                 "/tmp/mpmc-anchor");
  CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_OK);
  CHECK(names.shm[0] == '/');
#if defined(__APPLE__)
  arm(FAULT_SYSCONF, 1, EIO);
  CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_UNSUPPORTED);
#else
  arm(FAULT_OPEN, 1, ENOENT);
  CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_UNSUPPORTED);
#endif
}

static void test_namespace_discriminator_edges(void) {
  uint8_t discriminator[MPMC_SHM_DISCRIMINATOR_BYTES];
  size_t length = 0;
  CHECK(mpmc_shm_namespace_discriminator(discriminator,
                                         sizeof(discriminator), &length) == 1);
  CHECK(length != 0);
  CHECK(mpmc_shm_namespace_discriminator(discriminator, 0, &length) == 0);
#if defined(__APPLE__)
  arm(FAULT_SYSCONF, 1, EIO);
  CHECK(mpmc_shm_namespace_discriminator(discriminator,
                                         sizeof(discriminator), &length) == 0);
  arm_after(FAULT_SYSCONF, 1, 1, EIO);
  CHECK(mpmc_shm_namespace_discriminator(discriminator,
                                         sizeof(discriminator), &length) == 0);
  fake_sysctl_zero_length_remaining = 1;
  CHECK(mpmc_shm_namespace_discriminator(discriminator,
                                         sizeof(discriminator), &length) == 0);
#else
  arm(FAULT_OPEN, 1, ENOENT);
  CHECK(mpmc_shm_namespace_discriminator(discriminator,
                                         sizeof(discriminator), &length) == 0);
#endif
}

static int make_temp_dir(char *path, size_t capacity) {
  const char *base = getenv("TEST_TMPDIR");
  if (base == NULL || base[0] == '\0') {
    base = "/tmp";
  }
  if ((size_t)snprintf(path, capacity, "%s/mpmc-internals-XXXXXX", base) >=
      capacity) {
    return 0;
  }
  return mkdtemp(path) != NULL;
}

static int open_private_file(const char *dir, const char *name, int mode) {
  char path[MPMC_SHM_PATH_MAX];
  if ((size_t)snprintf(path, sizeof(path), "%s/%s", dir, name) >=
      sizeof(path)) {
    return -1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_CLOEXEC
  return open(path, O_RDWR | O_CREAT | O_CLOEXEC, mode);
}

static void test_open_sidecar_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_DIRECTORY
  int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(dir_fd >= 0);
  if (dir_fd < 0) {
    return;
  }
  CHECK(mpmc_shm_open_sidecar(-1, "sidecar") == -EBADF);
  int descriptor = mpmc_shm_open_sidecar(dir_fd, "sidecar");
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(mpmc_shm_open_sidecar(dir_fd, "missing/child") == -ENOENT);
  arm(FAULT_FSTAT, 1, EIO);
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-fstat") == -EIO);
  int loose = open_private_file(dir, "loose", 0644);
  CHECK(loose >= 0);
  if (loose >= 0) {
    close(loose);
  }
  CHECK(mpmc_shm_open_sidecar(dir_fd, "loose") == -EPERM);
  fake_statfs.f_flags = 0;
  fake_statfs_remaining = 1;
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-local") == -EPERM);
  arm(FAULT_FSTATAT, 1, EIO);
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-fstatat") == -EIO);
  arm(FAULT_FSTATAT, MPMC_SHM_SIDECAR_RETRIES, ENOENT);
  CHECK(mpmc_shm_open_sidecar(dir_fd, "sidecar-enoent") == -EIO);
  int mismatch = open_private_file(dir, "sidecar-mismatch", 0600);
  CHECK(mismatch >= 0);
  struct stat mismatch_stat;
  memset(&mismatch_stat, 0, sizeof(mismatch_stat));
  if (mismatch >= 0) {
    CHECK(fstat(mismatch, &mismatch_stat) == 0);
    close(mismatch);
  }
  fake_fstatat = mismatch_stat;
  fake_fstatat.st_ino ^= 1;
  fake_fstatat_remaining = 1;
  descriptor = mpmc_shm_open_sidecar(dir_fd, "sidecar-mismatch");
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  int dev_mismatch = open_private_file(dir, "sidecar-devmismatch", 0600);
  CHECK(dev_mismatch >= 0);
  struct stat dev_mismatch_stat;
  memset(&dev_mismatch_stat, 0, sizeof(dev_mismatch_stat));
  if (dev_mismatch >= 0) {
    CHECK(fstat(dev_mismatch, &dev_mismatch_stat) == 0);
    close(dev_mismatch);
  }
  fake_fstatat = dev_mismatch_stat;
  fake_fstatat.st_dev ^= 1;
  fake_fstatat_remaining = 1;
  descriptor = mpmc_shm_open_sidecar(dir_fd, "sidecar-devmismatch");
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  close(dir_fd);
  (void)unlink(dir);
}

static void test_revalidate_sidecar_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  int descriptor = open_private_file(dir, "sidecar", 0600);
  CHECK(dir_fd >= 0 && descriptor >= 0);
  if (dir_fd < 0 || descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                    "sidecar") == 1);
  arm(FAULT_FSTAT, 1, EIO);
  CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                    "sidecar") == 0);
  fake_statfs.f_flags = 0;
  fake_statfs_remaining = 1;
  CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                    "sidecar") == 0);
  int loose = open_private_file(dir, "loose", 0644);
  CHECK(loose >= 0);
  if (loose >= 0) {
    CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){loose, dir_fd}, "loose") ==
          0);
    close(loose);
  }
  arm(FAULT_FSTATAT, 1, EIO);
  CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                    "sidecar") == 0);
  memset(&fake_fstatat, 0, sizeof(fake_fstatat));
  fake_fstatat.st_mode = S_IFREG | 0644;
  fake_fstatat.st_uid = geteuid();
  fake_fstatat.st_nlink = 1;
  fake_fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                    "sidecar") == 0);
  struct stat real_sidecar;
  CHECK(fstat(descriptor, &real_sidecar) == 0);
  fake_fstatat = real_sidecar;
  fake_fstatat.st_ino ^= 1;
  fake_fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                    "sidecar") == 0);
  fake_fstatat = real_sidecar;
  fake_fstatat.st_dev ^= 1;
  fake_fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                    "sidecar") == 0);
  close(descriptor);
  close(dir_fd);
  (void)unlink(dir);
}

static int write_anchor(const char *dir, const uint8_t *bytes, size_t length) {
  char path[MPMC_SHM_PATH_MAX];
  if ((size_t)snprintf(path, sizeof(path), "%s/anchor", dir) >= sizeof(path)) {
    return 0;
  }
  int descriptor = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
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
  if ((size_t)snprintf(path, sizeof(path), "%s/anchor", dir) >= sizeof(path)) {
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
  memset(info, 0, sizeof(*info));
  (void)snprintf(info->dir_path, sizeof(info->dir_path), "%s", dir);
  info->dir_dev = dir_stat.st_dev;
  info->dir_ino = dir_stat.st_ino;
  info->anchor_dev = anchor_stat.st_dev;
  info->anchor_ino = anchor_stat.st_ino;
  memcpy(info->nonce, nonce, MPMC_SHM_NONCE_BYTES);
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
  arm(FAULT_FSTAT, 1, EIO);
  CHECK(mpmc_shm_open_anchor_dir(dir) == -EIO);
  CHECK(chmod(dir, 0755) == 0);
  CHECK(mpmc_shm_open_anchor_dir(dir) == -EPERM);
  CHECK(chmod(dir, 0700) == 0);
  fake_statfs.f_flags = 0;
  fake_statfs_remaining = 1;
  CHECK(mpmc_shm_open_anchor_dir(dir) == -ENOTSUP);
  (void)unlink(dir);
}

static void test_anchor_open_dir_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  mpmc_shm_anchor_info info;
  int dir_fd = -1;
  memset(&info, 0, sizeof(info));
  (void)snprintf(info.dir_path, sizeof(info.dir_path),
                 "/nonexistent-mpmc-parent/child");
  CHECK(mpmc_shm_anchor_open_dir(&info, &dir_fd) == MPMC_SHM_NOT_FOUND);
  char file[MPMC_SHM_PATH_MAX];
  (void)snprintf(file, sizeof(file), "%s/file", dir);
  int descriptor = open(file, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  (void)snprintf(info.dir_path, sizeof(info.dir_path), "%s", file);
  CHECK(mpmc_shm_anchor_open_dir(&info, &dir_fd) == MPMC_SHM_IO);
  (void)snprintf(info.dir_path, sizeof(info.dir_path), "%s", dir);
  CHECK(mpmc_shm_anchor_open_dir(&info, &dir_fd) == MPMC_SHM_OK);
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  arm_after(FAULT_FSTAT, 1, 1, EIO);
  CHECK(mpmc_shm_anchor_open_dir(&info, &dir_fd) == MPMC_SHM_IO);
  char subdir[MPMC_SHM_PATH_MAX];
  (void)snprintf(subdir, sizeof(subdir), "%s/newdir", dir);
  (void)snprintf(info.dir_path, sizeof(info.dir_path), "%s", subdir);
  CHECK(mpmc_shm_anchor_open_dir(&info, &dir_fd) == MPMC_SHM_OK);
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  CHECK(rmdir(subdir) == 0);
  (void)unlink(file);
  (void)unlink(dir);
}

static void test_anchor_open_locked_edges(void) {
  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  char path[MPMC_SHM_PATH_MAX];
  (void)snprintf(path, sizeof(path), "%s/anchor", dir);
  mpmc_shm_anchor_info info;
  memset(&info, 0, sizeof(info));
  int descriptor = -1;
  CHECK(mpmc_shm_anchor_open_locked(&info, -1, &descriptor) == MPMC_SHM_IO);
  arm(FAULT_FSTAT, 1, EIO);
  int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(dir_fd >= 0);
  if (dir_fd >= 0) {
    CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
          MPMC_SHM_IO);
    close(dir_fd);
  }
  descriptor = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(chmod(path, 0644) == 0);
  dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(dir_fd >= 0);
  if (dir_fd >= 0) {
    CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
          MPMC_SHM_PERMISSION);
    close(dir_fd);
  }
  CHECK(chmod(path, 0600) == 0);
  dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(dir_fd >= 0);
  if (dir_fd >= 0) {
    fake_statfs.f_flags = 0;
    fake_statfs_remaining = 1;
    CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
          MPMC_SHM_PERMISSION);
    struct stat variant;
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to AT_SYMLINK_NOFOLLOW
    CHECK(fstatat(dir_fd, "anchor", &variant, AT_SYMLINK_NOFOLLOW) == 0);
    arm(FAULT_FSTATAT, 1, EIO);
    CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
          MPMC_SHM_MISMATCH);
    fake_fstatat = variant;
    fake_fstatat.st_mode = S_IFREG | 0644;
    fake_fstatat_remaining = 1;
    CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
          MPMC_SHM_MISMATCH);
    fake_fstatat = variant;
    fake_fstatat.st_dev ^= 1;
    fake_fstatat_remaining = 1;
    CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
          MPMC_SHM_MISMATCH);
  }
  int holder = open(path, O_RDWR | O_CLOEXEC);
  CHECK(dir_fd >= 0 && holder >= 0);
  if (dir_fd >= 0 && holder >= 0) {
    CHECK(flock(holder, LOCK_EX) == 0);
    fake_clock_ms = 0;
    fake_clock_step = 3000;
    fake_clock_remaining = 8;
    CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
          MPMC_SHM_TIMEOUT);
    fake_clock_remaining = 0;
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to LOCK_UN
    CHECK(flock(holder, LOCK_UN) == 0);
  }
  if (holder >= 0) {
    close(holder);
  }
  struct stat anchor_stat;
  CHECK(fstatat(dir_fd, "anchor", &anchor_stat, AT_SYMLINK_NOFOLLOW) == 0);
  fake_fstatat = anchor_stat;
  fake_fstatat.st_ino ^= 1;
  fake_fstatat_remaining = 1;
  CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
        MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_anchor_open_locked(&info, dir_fd, &descriptor) ==
        MPMC_SHM_OK);
  if (descriptor >= 0) {
    close(descriptor);
  }
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  (void)unlink(path);
  (void)unlink(dir);
}

static void test_anchor_read_nonce_edges(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  memset(nonce, 0x11, sizeof(nonce));
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_OK);
  close(descriptor);

  descriptor = make_temp_file();
  uint8_t zeros[MPMC_SHM_NONCE_BYTES] = {0};
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    CHECK(pwrite(descriptor, zeros, sizeof(zeros), 0) ==
          (ssize_t)sizeof(zeros));
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_CORRUPT);
    close(descriptor);
  }

  descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    arm(FAULT_OPEN, 1, EACCES);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    arm(FAULT_PWRITE, 1, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    CHECK(ftruncate(descriptor, 0) == 0);
    arm(FAULT_FTRUNCATE, 1, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    CHECK(ftruncate(descriptor, 0) == 0);
    arm(FAULT_FSYNC, 1, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    CHECK(ftruncate(descriptor, 0) == 0);
    arm_after(FAULT_PREAD, 1, 1, EIO);
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_IO);
    CHECK(ftruncate(descriptor, 0) == 0);
    fake_read_zero_remaining = 1;
    CHECK(mpmc_shm_anchor_read_nonce(descriptor, nonce) == MPMC_SHM_CORRUPT);
    close(descriptor);
  }
}

static void test_anchor_resolve_edges(void) {
  mpmc_shm_anchor_info info;
  int dir_fd = -1;
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "relative", 1);
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_IO);
  static char long_root[4096];
  long_root[0] = '/';
  memset(long_root + 1, 'a', 4091);
  long_root[4092] = '\0';
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", long_root, 1);
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_IO);
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "/nonexistent-mpmc-parent/child", 1);
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_NOT_FOUND);

  char dir[MPMC_SHM_PATH_MAX];
  CHECK(make_temp_dir(dir, sizeof(dir)) == 1);
  char path[MPMC_SHM_PATH_MAX];
  (void)snprintf(path, sizeof(path), "%s/anchor", dir);
  CHECK(mkdir(path, 0700) == 0);
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", dir, 1);
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_IO);
  CHECK(rmdir(path) == 0);
  uint8_t zeros[MPMC_SHM_NONCE_BYTES] = {0};
  CHECK(write_anchor(dir, zeros, sizeof(zeros)) == 1);
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_CORRUPT);
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  memset(nonce, 0x22, sizeof(nonce));
  CHECK(write_anchor(dir, nonce, sizeof(nonce)) == 1);
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_OK);
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  unsetenv("MPMC_SHM_TEST_ANCHOR_DIR");
  (void)unlink(path);
  (void)unlink(dir);
}

static void test_revalidate_anchor_edges(void) {
  mpmc_shm_anchor_info info;
  char dir[MPMC_SHM_PATH_MAX];
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  memset(nonce, 0x33, sizeof(nonce));
  int dir_fd = setup_anchor(&info, dir, sizeof(dir), nonce);
  CHECK(dir_fd >= 0);
  if (dir_fd < 0) {
    return;
  }
  char path[MPMC_SHM_PATH_MAX];
  (void)snprintf(path, sizeof(path), "%s/anchor", dir);
  struct stat dir_stat;
  struct stat anchor_stat;
  CHECK(fstat(dir_fd, &dir_stat) == 0);
  CHECK(fstatat(dir_fd, "anchor", &anchor_stat, AT_SYMLINK_NOFOLLOW) == 0);

  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 1);
  arm(FAULT_FSTAT, 1, EIO);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  CHECK(chmod(dir, 0755) == 0);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  CHECK(chmod(dir, 0700) == 0);
  fake_statfs.f_flags = 0;
  fake_statfs_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  info.dir_dev ^= 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  info.dir_dev ^= 1;
  info.dir_ino ^= 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  info.dir_ino ^= 1;
  char saved[MPMC_SHM_PATH_MAX];
  memcpy(saved, info.dir_path, sizeof(saved));
  (void)snprintf(info.dir_path, sizeof(info.dir_path), "%s/missing", dir);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  memcpy(info.dir_path, saved, sizeof(saved));
  fake_path_stat = dir_stat;
  fake_path_stat.st_mode = S_IFDIR | 0755;
  fake_path_stat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_path_stat = dir_stat;
  fake_path_stat.st_dev ^= 1;
  fake_path_stat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_path_stat = dir_stat;
  fake_path_stat.st_ino ^= 1;
  fake_path_stat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  arm(FAULT_FSTATAT, 1, EIO);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_fstatat = anchor_stat;
  fake_fstatat.st_mode = S_IFREG | 0644;
  fake_fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_fstatat = anchor_stat;
  fake_fstatat.st_dev ^= 1;
  fake_fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_fstatat = anchor_stat;
  fake_fstatat.st_ino ^= 1;
  fake_fstatat_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  arm(FAULT_OPENAT, 1, EACCES);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  arm_after(FAULT_FSTAT, 1, 1, EIO);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_stat_sequence[0] = dir_stat;
  fake_stat_sequence[1] = anchor_stat;
  fake_stat_sequence[1].st_mode = S_IFREG | 0644;
  fake_stat_sequence_remaining = 2;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_stat_sequence[0] = dir_stat;
  fake_stat_sequence[1] = anchor_stat;
  fake_statfs_skip = 1;
  fake_statfs.f_flags = 0;
  fake_statfs_remaining = 1;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_stat_sequence[0] = dir_stat;
  fake_stat_sequence[1] = anchor_stat;
  fake_stat_sequence[1].st_dev ^= 1;
  fake_stat_sequence_remaining = 2;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  fake_stat_sequence[0] = dir_stat;
  fake_stat_sequence[1] = anchor_stat;
  fake_stat_sequence[1].st_ino ^= 1;
  fake_stat_sequence_remaining = 2;
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  arm(FAULT_PREAD, 1, EIO);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  uint8_t other[MPMC_SHM_NONCE_BYTES];
  memset(other, 0x44, sizeof(other));
  CHECK(write_anchor(dir, other, sizeof(other)) == 1);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 0);
  CHECK(write_anchor(dir, nonce, sizeof(nonce)) == 1);
  CHECK(mpmc_shm_revalidate_anchor(&info, dir_fd) == 1);
  close(dir_fd);
  (void)unlink(path);
  (void)unlink(dir);
}

static void test_live_record_helpers(void) {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  memset(nonce, 0x55, sizeof(nonce));
  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  live_record_fields fields = {MPMC_SHM_LIVE_COMMITTED, 123};
  CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 1);
  mpmc_shm_live_record record;
  CHECK(mpmc_shm_read_live_record(descriptor, &record) == 1);
  CHECK(record.state == MPMC_SHM_LIVE_COMMITTED);
  CHECK(record.name_hash == 123);
  CHECK(mpmc_shm_read_live_record_ex(descriptor, &record) == 1);
  CHECK(mpmc_shm_read_live_record_reader(descriptor, &record) == 1);
  close(descriptor);

  CHECK(mpmc_shm_read_live_record(-1, &record) == 0);
  descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    arm(FAULT_PWRITE, 1, EIO);
    CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 0);
    arm(FAULT_FTRUNCATE, 1, EIO);
    CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 0);
    arm(FAULT_FSYNC, 1, EIO);
    CHECK(mpmc_shm_write_live_record(descriptor, nonce, fields) == 0);
    CHECK(ftruncate(descriptor, 0) == 0);
    arm(FAULT_FLOCK, 1, EBADF);
    CHECK(mpmc_shm_read_live_record_reader(descriptor, &record) == 0);
    mpmc_shm_live_record seeded;
    mpmc_shm_live_record_set(&seeded, nonce,
                             (live_record_fields){MPMC_SHM_LIVE_CREATING, 7});
    fake_pread_bytes = (const uint8_t *)&seeded;
    fake_pread_size = sizeof(seeded);
    fake_pread_remaining = 1;
    CHECK(mpmc_shm_read_live_record_reader(descriptor, &record) == 1);
    close(descriptor);
  }
}

static void test_validate_shm_fd_edges(void) {
  uint64_t size = 0;
  int pipe_fds[2];
  CHECK(pipe(pipe_fds) == 0);
  CHECK(mpmc_shm_validate_shm_fd(pipe_fds[0], &size) == MPMC_SHM_PERMISSION);
  close(pipe_fds[0]);
  close(pipe_fds[1]);

  int descriptor = make_temp_file();
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  memset(&fake_stat, 0, sizeof(fake_stat));
  fake_stat.st_uid = geteuid();
  fake_stat.st_nlink = 1;
  fake_stat.st_size = MPMC_SHM_PREFIX_BYTES;
#if defined(__APPLE__)
  fake_stat.st_mode = 0;
  fake_stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_OK);
#endif
  fake_stat.st_mode = S_IFREG | 0600;
  fake_stat.st_uid = geteuid() + 1;
  fake_stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_PERMISSION);
  fake_stat.st_uid = geteuid();
  fake_stat.st_mode = S_IFREG | 0644;
  fake_stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_PERMISSION);
  fake_stat.st_mode = S_IFREG | 0600;
  fake_stat.st_size = -1;
  fake_stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_IO);
  fake_stat.st_size = 0;
  fake_stat_remaining = 1;
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_CORRUPT);
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_CORRUPT);
  CHECK(ftruncate(descriptor, (off_t)MPMC_SHM_PREFIX_BYTES) == 0);
  CHECK(mpmc_shm_validate_shm_fd(descriptor, &size) == MPMC_SHM_OK);
  close(descriptor);
}

static void test_open_existing_cloexec_failure(void) {
  char name[64];
  (void)snprintf(name, sizeof(name), "/mpmc-internals-%ld", (long)getpid());
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_EXCL
  int descriptor = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
  CHECK(descriptor >= 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(mpmc_shm_open_existing(name) >= 0);
  arm(FAULT_FCNTL, 1, EBADF);
  fcntl_fail_command = F_SETFD;
  CHECK(mpmc_shm_open_existing(name) == -1);
  CHECK(errno == EBADF);
  CHECK(shm_unlink(name) == 0);
}

static void test_snprintf_failure_edges(void) {
  mpmc_shm_anchor_info info;
  mpmc_shm_names names;
  memset(&info, 0, sizeof(info));
  (void)snprintf(info.anchor_path, sizeof(info.anchor_path), "%s",
                 "/tmp/mpmc-anchor");
  for (int call = 0; call < 4; ++call) {
    arm(FAULT_SNPRINTF, 1, 0);
    fake_snprintf_skip = call;
    fake_snprintf_result = -1;
    CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_IO);
    arm(FAULT_SNPRINTF, 1, 0);
    fake_snprintf_skip = call;
    fake_snprintf_result = INT_MAX;
    CHECK(mpmc_shm_build_names("name", &info, &names) == MPMC_SHM_IO);
  }
  char dir[MPMC_SHM_PATH_MAX];
  unsetenv("MPMC_SHM_TEST_ANCHOR_DIR");
  arm(FAULT_SNPRINTF, 1, 0);
  fake_snprintf_skip = 0;
  fake_snprintf_result = -1;
  CHECK(mpmc_shm_anchor_dir_path(dir, sizeof(dir)) == MPMC_SHM_IO);
  setenv("TEST_TMPDIR", "/tmp/x", 1);
  char out[64];
  arm(FAULT_SNPRINTF, 1, 0);
  fake_snprintf_skip = 0;
  fake_snprintf_result = -1;
  CHECK(mpmc_shm_test_anchor_root(out, sizeof(out)) == -1);
  unsetenv("TEST_TMPDIR");
  setenv("MPMC_SHM_TEST_ANCHOR_DIR", "/tmp/mpmc-anchor-snprintf", 1);
  int dir_fd = -1;
  arm(FAULT_SNPRINTF, 1, 0);
  fake_snprintf_skip = 0;
  fake_snprintf_result = -1;
  CHECK(mpmc_shm_anchor_resolve(&info, &dir_fd) == MPMC_SHM_IO);
  unsetenv("MPMC_SHM_TEST_ANCHOR_DIR");
}

int main(void) {
  reset_faults();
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
  test_snprintf_failure_edges();
  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): fixed-format diagnostic to stderr; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm internals failure(s)\n", failures);
    return 1;
  }
  puts("shm_internals: ok");
  return 0;
}
// NOLINTEND(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers,cppcoreguidelines-avoid-non-const-global-variables,concurrency-mt-unsafe,hicpp-signed-bitwise,clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling,readability-identifier-length,readability-function-cognitive-complexity,bugprone-easily-swappable-parameters,cppcoreguidelines-init-variables,google-readability-casting,clang-analyzer-optin.core.EnumCastOutOfRange)
