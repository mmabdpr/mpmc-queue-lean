/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Fixed-size shared-file barrier for a synchronized cross-process start.
 *
 * The file is created and removed by the external runner, never by the
 * benchmark. Layout (little-endian, 64 bytes used, 4096 bytes mapped):
 *
 *   offset 0  u64 magic = 0x4c43424152524931 ("LCBARRI1")
 *   offset 8  u32 version = 1
 *   offset 12 u32 count
 *   offset 16 u64 ready_mask (one atomic bit per stream)
 *   offset 24 u64 go (0 = waiting, 1 = released, 2 = aborted)
 *   offset 32 u64 abort (0 = running, 1 = give up)
 *   offset 40..63 reserved
 *
 * `go` is the terminal state: a new join is refused after either release or
 * abort. `barrier_admin` creates the file exclusively, releases it with a
 * compare-exchange from waiting, and aborts with the same transition. The
 * measured harness only opens an existing file; it never creates or unlinks
 * one.
 */

#ifndef LARGE_COMPARE_COMMON_BARRIER_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_BARRIER_H

#include "common/stats.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace large_compare {

inline constexpr std::uint64_t kBarrierMagic = UINT64_C(0x4c43424152524931);
inline constexpr std::uint32_t kBarrierVersion = 1;
inline constexpr std::uint32_t kBarrierMaxStreams = 64;
inline constexpr std::size_t kBarrierHeaderBytes = 64;
inline constexpr std::size_t kBarrierBytes = 4096;
inline constexpr std::size_t kBarrierVersionOffset = 8;
inline constexpr std::size_t kBarrierCountOffset = 12;
inline constexpr std::size_t kBarrierReadyMaskOffset = 16;
inline constexpr std::size_t kBarrierGoOffset = 24;
inline constexpr std::size_t kBarrierAbortOffset = 32;
inline constexpr std::size_t kBarrierReservedOffset = 40;
inline constexpr std::size_t kBarrierReservedBytes =
    kBarrierHeaderBytes - kBarrierReservedOffset;
inline constexpr std::uint64_t kBarrierSpinMask = 0xffU;

/* Natural alignment already matches the documented offsets. */
struct barrier_layout {
  std::uint64_t magic = 0;
  std::uint32_t version = 0;
  std::uint32_t count = 0;
  std::uint64_t ready_mask = 0;
  std::uint64_t go = 0;
  std::uint64_t abort = 0;
  std::array<std::uint8_t, kBarrierReservedBytes> reserved{};
};

static_assert(offsetof(barrier_layout, magic) == 0, "barrier magic offset");
static_assert(offsetof(barrier_layout, version) == kBarrierVersionOffset,
              "barrier version offset");
static_assert(offsetof(barrier_layout, count) == kBarrierCountOffset,
              "barrier count offset");
static_assert(offsetof(barrier_layout, ready_mask) == kBarrierReadyMaskOffset,
              "barrier ready_mask offset");
static_assert(offsetof(barrier_layout, go) == kBarrierGoOffset,
              "barrier go offset");
static_assert(offsetof(barrier_layout, abort) == kBarrierAbortOffset,
              "barrier abort offset");
static_assert(sizeof(barrier_layout) == kBarrierHeaderBytes,
              "barrier layout size");

inline auto barrier_full_mask(std::uint32_t count) -> std::uint64_t {
  return count >= kBarrierMaxStreams ? UINT64_MAX : (UINT64_C(1) << count) - 1;
}

/*
 * Reader side used by every measured stream. Open an existing file, validate
 * its header, mark this stream ready, and wait for the runner's go. A waiting
 * stream fails if a peer aborts; after go the release is latched.
 */
class external_barrier {
public:
  external_barrier() = default;
  ~external_barrier() { close(); }

  external_barrier(const external_barrier &) = delete;
  auto operator=(const external_barrier &) -> external_barrier & = delete;

  external_barrier(external_barrier &&other) noexcept { move_from(other); }

  auto operator=(external_barrier &&other) noexcept -> external_barrier & {
    if (this != &other) {
      close();
      move_from(other);
    }
    return *this;
  }

  auto open(const std::string &path, std::uint32_t count, std::string &error,
            bool allow_terminal = false) -> bool {
    if (count == 0 || count > kBarrierMaxStreams) {
      error = "invalid external barrier stream count";
      return false;
    }
    if (path.empty()) {
      error = "external barrier path is empty";
      return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): open is variadic by POSIX
    const int descriptor = ::open(path.c_str(), O_RDWR, 0);
    if (descriptor < 0) {
      error = std::string("open external barrier failed: ") + error_text(errno);
      return false;
    }
    struct stat info {};
    bool succeeded = true;
    if (::fstat(descriptor, &info) != 0) {
      error = std::string("stat external barrier failed: ") + error_text(errno);
      succeeded = false;
    } else if (info.st_size < static_cast<off_t>(kBarrierHeaderBytes)) {
      error = "external barrier file is too small";
      succeeded = false;
    }
    void *base = nullptr;
    if (succeeded) {
      base = ::mmap(nullptr, kBarrierBytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                    descriptor, 0);
      if (base == MAP_FAILED) {
        error =
            std::string("mmap external barrier failed: ") + error_text(errno);
        succeeded = false;
        base = nullptr;
      }
    }
    ::close(descriptor);
    if (!succeeded) {
      return false;
    }
    close();
    base_ = static_cast<std::uint8_t *>(base);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): mapped barrier storage has the fixed barrier layout
    header_ = reinterpret_cast<barrier_layout *>(base_);
    const std::uint64_t magic =
        __atomic_load_n(&header_->magic, __ATOMIC_ACQUIRE);
    const std::uint32_t version =
        __atomic_load_n(&header_->version, __ATOMIC_ACQUIRE);
    const std::uint32_t stream_count =
        __atomic_load_n(&header_->count, __ATOMIC_ACQUIRE);
    if (magic != kBarrierMagic || version != kBarrierVersion ||
        stream_count != count) {
      error = "external barrier header mismatch";
      close();
      return false;
    }
    if (!allow_terminal &&
        __atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) != 0) {
      error = "external barrier is single-use and already terminal";
      close();
      return false;
    }
    count_ = count;
    return true;
  }

  void close() {
    if (base_ != nullptr) {
      ::munmap(base_, kBarrierBytes);
      base_ = nullptr;
      header_ = nullptr;
      count_ = 0;
    }
  }

  [[nodiscard]] auto valid() const -> bool { return header_ != nullptr; }
  [[nodiscard]] auto count() const -> std::uint32_t { return count_; }

  auto mark_ready(std::uint32_t index, std::string &error) -> bool {
    if (!valid()) {
      error = "external barrier is not open";
      return false;
    }
    if (index >= count_) {
      error = "external barrier stream index is out of range";
      return false;
    }
    if (__atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) != 0) {
      error = "external barrier is single-use and already terminal";
      return false;
    }
    const std::uint64_t old = __atomic_fetch_or(
        &header_->ready_mask, UINT64_C(1) << index, __ATOMIC_RELEASE);
    if ((old & (UINT64_C(1) << index)) != 0) {
      error = "external barrier stream index is already ready";
      return false;
    }
    /* Publish the ready bit before returning. A release that observes this bit
     * is a valid release for this arrival; it must not be rejected by a second
     * go check. A concurrent abort is handled by wait_go. */
    return true;
  }

  [[nodiscard]] auto ready_mask() const -> std::uint64_t {
    return valid() ? __atomic_load_n(&header_->ready_mask, __ATOMIC_ACQUIRE)
                   : 0;
  }

  [[nodiscard]] auto go() const -> bool {
    return valid() &&
           __atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) == UINT64_C(1);
  }

  auto release_go() -> bool {
    if (!valid()) {
      return false;
    }
    const std::uint64_t ready =
        __atomic_load_n(&header_->ready_mask, __ATOMIC_ACQUIRE);
    if ((ready & barrier_full_mask(count_)) != barrier_full_mask(count_)) {
      return false;
    }
    std::uint64_t expected = 0;
    return __atomic_compare_exchange_n(&header_->go, &expected, UINT64_C(1),
                                       false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED);
  }

  [[nodiscard]] auto go_value() const -> std::uint64_t {
    return valid() ? __atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) : 0;
  }

  [[nodiscard]] auto abort_value() const -> std::uint64_t {
    return valid() ? __atomic_load_n(&header_->abort, __ATOMIC_ACQUIRE) : 0;
  }

  [[nodiscard]] auto aborted() const -> bool {
    return valid() &&
           (__atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) == UINT64_C(2) ||
            __atomic_load_n(&header_->abort, __ATOMIC_ACQUIRE) != 0);
  }

  void abort() {
    if (valid()) {
      std::uint64_t expected = 0;
      if (__atomic_compare_exchange_n(&header_->go, &expected, UINT64_C(2),
                                      false, __ATOMIC_RELEASE,
                                      __ATOMIC_RELAXED)) {
        __atomic_store_n(&header_->abort, UINT64_C(1), __ATOMIC_RELEASE);
      }
    }
  }

  /*
   * Wait for the runner's go. `poll` is sampled every 256 spins and may fail
   * the wait (for example when a forked worker dies); it receives the error
   * text. Go and abort are read on every spin. The two-argument overload is
   * the plain wait.
   */
  template <typename Poll>
  auto wait_go(std::uint64_t deadline_ns, std::string &error,
               Poll &&poll) -> bool {
    if (!valid()) {
      error = "external barrier is not open";
      return false;
    }
    std::uint64_t spins = 0;
    for (;;) {
      if (__atomic_load_n(&header_->abort, __ATOMIC_ACQUIRE) != 0 ||
          __atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) == UINT64_C(2)) {
        error = "aborted by a peer stream";
        return false;
      }
      if (__atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) == UINT64_C(1)) {
        return true;
      }
      if ((spins++ & kBarrierSpinMask) == 0) {
        if (now_ns() > deadline_ns) {
          error = "start deadline exceeded";
          return false;
        }
        if (!std::forward<Poll>(poll)(error)) {
          return false;
        }
      }
      spin_pause();
    }
  }

  auto wait_go(std::uint64_t deadline_ns, std::string &error) -> bool {
    return wait_go(deadline_ns, error, [](std::string &) { return true; });
  }

private:
  void move_from(external_barrier &other) noexcept {
    base_ = other.base_;
    header_ = other.header_;
    count_ = other.count_;
    other.base_ = nullptr;
    other.header_ = nullptr;
    other.count_ = 0;
  }

  std::uint8_t *base_ = nullptr;
  barrier_layout *header_ = nullptr;
  std::uint32_t count_ = 0;
};

/*
 * Aborts the barrier when the attempt ends before go. The supervisor releases
 * the guard as soon as it observes go, so a later transfer failure does not
 * abort sibling streams that already started. A guard around an unopened or
 * closed barrier is a no-op.
 */
class barrier_abort_guard {
public:
  explicit barrier_abort_guard(external_barrier &barrier)
      : barrier_(&barrier) {}
  ~barrier_abort_guard() {
    if (!released_) {
      barrier_->abort();
    }
  }

  barrier_abort_guard(const barrier_abort_guard &) = delete;
  auto operator=(const barrier_abort_guard &) -> barrier_abort_guard & = delete;
  barrier_abort_guard(barrier_abort_guard &&) = delete;
  auto operator=(barrier_abort_guard &&) -> barrier_abort_guard & = delete;

  void release() { released_ = true; }

private:
  external_barrier *barrier_;
  bool released_ = false;
};

/*
 * Runner/test side. Creates a fresh barrier file and releases or aborts it.
 * This is not used by a measured worker; the Python runner owns the production
 * counterpart of this layout.
 */
class barrier_admin {
public:
  barrier_admin() = default;
  ~barrier_admin() { close(); }

  barrier_admin(const barrier_admin &) = delete;
  auto operator=(const barrier_admin &) -> barrier_admin & = delete;
  barrier_admin(barrier_admin &&) = delete;
  auto operator=(barrier_admin &&) -> barrier_admin & = delete;

  auto create(const std::string &path, std::uint32_t count,
              std::string &error) -> bool {
    if (count == 0 || count > kBarrierMaxStreams) {
      error = "invalid external barrier stream count";
      return false;
    }
    if (path.empty()) {
      error = "external barrier path is empty";
      return false;
    }
    const int descriptor =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): open is variadic by POSIX
        ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (descriptor < 0) {
      error =
          std::string("create external barrier failed: ") + error_text(errno);
      return false;
    }
    bool succeeded = true;
    if (::ftruncate(descriptor, static_cast<off_t>(kBarrierBytes)) != 0) {
      error =
          std::string("truncate external barrier failed: ") + error_text(errno);
      succeeded = false;
    }
    void *base = nullptr;
    if (succeeded) {
      base = ::mmap(nullptr, kBarrierBytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                    descriptor, 0);
      if (base == MAP_FAILED) {
        error =
            std::string("mmap external barrier failed: ") + error_text(errno);
        succeeded = false;
        base = nullptr;
      }
    }
    ::close(descriptor);
    if (!succeeded) {
      return false;
    }
    close();
    base_ = static_cast<std::uint8_t *>(base);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): mapped barrier storage has the fixed barrier layout
    header_ = reinterpret_cast<barrier_layout *>(base_);
    count_ = count;
    std::memset(base_, 0, kBarrierBytes);
    __atomic_store_n(&header_->magic, kBarrierMagic, __ATOMIC_RELAXED);
    __atomic_store_n(&header_->version, kBarrierVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&header_->count, count, __ATOMIC_RELEASE);
    return true;
  }

  void close() {
    if (base_ != nullptr) {
      ::munmap(base_, kBarrierBytes);
      base_ = nullptr;
      header_ = nullptr;
      count_ = 0;
    }
  }

  [[nodiscard]] auto valid() const -> bool { return header_ != nullptr; }
  [[nodiscard]] auto count() const -> std::uint32_t { return count_; }

  auto wait_ready(std::uint64_t deadline_ns, std::string &error) const -> bool {
    if (!valid()) {
      error = "external barrier is not open";
      return false;
    }
    const std::uint64_t full = barrier_full_mask(count_);
    for (;;) {
      if ((__atomic_load_n(&header_->ready_mask, __ATOMIC_ACQUIRE) & full) ==
          full) {
        return true;
      }
      if (__atomic_load_n(&header_->abort, __ATOMIC_ACQUIRE) != 0) {
        error = "external barrier aborted";
        return false;
      }
      if (now_ns() > deadline_ns) {
        error = "external barrier ready deadline exceeded";
        return false;
      }
      spin_pause();
    }
  }

  [[nodiscard]] auto ready_mask() const -> std::uint64_t {
    return valid() ? __atomic_load_n(&header_->ready_mask, __ATOMIC_ACQUIRE)
                   : 0;
  }

  auto release_go() -> bool {
    if (!valid()) {
      return false;
    }
    const std::uint64_t ready =
        __atomic_load_n(&header_->ready_mask, __ATOMIC_ACQUIRE);
    if ((ready & barrier_full_mask(count_)) != barrier_full_mask(count_)) {
      return false;
    }
    std::uint64_t expected = 0;
    return __atomic_compare_exchange_n(&header_->go, &expected, UINT64_C(1),
                                       false, __ATOMIC_RELEASE,
                                       __ATOMIC_RELAXED);
  }

  [[nodiscard]] auto go_value() const -> std::uint64_t {
    return valid() ? __atomic_load_n(&header_->go, __ATOMIC_ACQUIRE) : 0;
  }

  [[nodiscard]] auto abort_value() const -> std::uint64_t {
    return valid() ? __atomic_load_n(&header_->abort, __ATOMIC_ACQUIRE) : 0;
  }

  void abort() {
    if (valid()) {
      std::uint64_t expected = 0;
      if (__atomic_compare_exchange_n(&header_->go, &expected, UINT64_C(2),
                                      false, __ATOMIC_RELEASE,
                                      __ATOMIC_RELAXED)) {
        __atomic_store_n(&header_->abort, UINT64_C(1), __ATOMIC_RELEASE);
      }
    }
  }

private:
  std::uint8_t *base_ = nullptr;
  barrier_layout *header_ = nullptr;
  std::uint32_t count_ = 0;
};

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_BARRIER_H
