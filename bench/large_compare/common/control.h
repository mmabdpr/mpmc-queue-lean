/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Cross-process control region for the large-object comparison harness.
 *
 * The region is a flat array of 64-bit words. Producers and consumers are
 * separate processes; every shared field is accessed with GCC/Clang atomic
 * builtins so the layout does not depend on std::atomic's C++ object model.
 */

#ifndef LARGE_COMPARE_COMMON_CONTROL_H
#define LARGE_COMPARE_COMMON_CONTROL_H

#include "common/stats.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <ctime>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace large_compare {

inline constexpr std::uint64_t kControlMagic = UINT64_C(0x4c434354524c3031);
inline constexpr std::uint64_t kControlVersion = 1;

/* Fixed word offsets. Words 32..63 are reserved for future fields. */
enum control_word : std::uint8_t {
  kCtlMagic = 0,
  kCtlVersion = 1,
  kCtlProducerReady = 2,
  kCtlConsumerReady = 3,
  kCtlStart = 4,
  kCtlStartNs = 5,
  kCtlProducerDoneNs = 6,
  kCtlConsumerDoneNs = 7,
  kCtlCompletedChunks = 8,
  kCtlValidatedBytes = 9,
  kCtlProducerError = 10,
  kCtlConsumerError = 11,
  kCtlProducerErrorText = 12, /* 8 words, 64 bytes */
  kCtlConsumerErrorText = 20, /* 8 words, 64 bytes */
  kCtlProducerAcks = 28,
  kCtlConsumerAcks = 29,
  kCtlChunkCount = 30,
  kCtlSizeWords = 31,
  kCtlAbort = 32,
  kCtlProducerStartNs = 33,
  kCtlConsumerStartNs = 34,
  kCtlWindow = 35,
  kCtlTouchSink = 36,
  kCtlSupervisorPid = 37,
  kCtlProducerEndpoint = 38,
  kCtlConsumerEndpoint = 39,
  kCtlFixedWords = 64
};

inline constexpr std::size_t kErrorTextWords = 8;
inline constexpr std::size_t kErrorTextBytes = kErrorTextWords * 8;

inline std::uint64_t control_bitmap_words(std::uint64_t chunk_count) {
  return (chunk_count + 63) / 64;
}

inline bool control_size_words(std::uint64_t chunk_count, std::uint64_t window,
                               std::uint64_t &words) {
  if (chunk_count == 0 || chunk_count > (UINT64_C(1) << 24U)) {
    return false;
  }
  /* Timestamps use a W-entry ring. The credit window bounds outstanding
   * chunks, so an entry cannot be overwritten while its chunk is in flight. */
  if (window == 0 || window > 64 || window > chunk_count) {
    return false;
  }
  const std::uint64_t bitmap = control_bitmap_words(chunk_count);
  if (kCtlFixedWords > UINT64_MAX - bitmap ||
      kCtlFixedWords + bitmap > UINT64_MAX - window) {
    return false;
  }
  words = kCtlFixedWords + bitmap + window;
  return words <= SIZE_MAX / sizeof(std::uint64_t);
}

inline std::uint64_t control_load(const std::uint64_t *p, int order) {
  return __atomic_load_n(p, order);
}

inline void control_store(std::uint64_t *p, std::uint64_t value, int order) {
  __atomic_store_n(p, value, order);
}

inline std::string control_unique_name(std::uint64_t sequence) {
  char buffer[64];
  (void)std::snprintf(buffer, sizeof(buffer), "/lcc-%lx-%x",
                      static_cast<unsigned long>(::getpid()),
                      static_cast<unsigned>(sequence));
  return std::string(buffer);
}

class control_region {
public:
  control_region() = default;
  ~control_region() { close(true); }

  control_region(const control_region &) = delete;
  control_region &operator=(const control_region &) = delete;

  control_region(control_region &&other) noexcept { move_from(other); }

  control_region &operator=(control_region &&other) noexcept {
    if (this != &other) {
      close(true);
      move_from(other);
    }
    return *this;
  }

  bool create(const std::string &name, std::uint64_t chunk_count,
              std::uint64_t window, std::string &error) {
    std::uint64_t words = 0;
    if (!control_size_words(chunk_count, window, words)) {
      error = "invalid control geometry";
      return false;
    }
    const std::size_t bytes = static_cast<std::size_t>(words) * 8;
    const int fd = ::shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
      error =
          std::string("shm_open failed: ") + large_compare::error_text(errno);
      return false;
    }
    bool ok = true;
#if defined(__linux__)
    /* Back the tiny control mapping so a full /dev/shm cannot SIGBUS later. */
    const int allocated = ::posix_fallocate(fd, 0, static_cast<off_t>(bytes));
    if (allocated != 0 && allocated != EOPNOTSUPP && allocated != ENOSYS) {
      error = std::string("posix_fallocate failed: ") +
              large_compare::error_text(allocated);
      ok = false;
    }
#endif
    if (ok && ::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
      error =
          std::string("ftruncate failed: ") + large_compare::error_text(errno);
      ok = false;
    }
    void *base = nullptr;
    if (ok) {
      base = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (base == MAP_FAILED) {
        error = std::string("mmap failed: ") + large_compare::error_text(errno);
        ok = false;
        base = nullptr;
      }
    }
    ::close(fd);
    if (!ok) {
      ::shm_unlink(name.c_str());
      return false;
    }
    close(false);
    name_ = name;
    base_ = static_cast<std::uint64_t *>(base);
    size_words_ = words;
    chunk_count_ = chunk_count;
    window_ = window;
    owner_ = true;
    std::memset(base_, 0, bytes);
    control_store(word(kCtlMagic), kControlMagic, __ATOMIC_RELAXED);
    control_store(word(kCtlVersion), kControlVersion, __ATOMIC_RELAXED);
    control_store(word(kCtlChunkCount), chunk_count, __ATOMIC_RELAXED);
    control_store(word(kCtlWindow), window, __ATOMIC_RELAXED);
    control_store(word(kCtlSupervisorPid),
                  static_cast<std::uint64_t>(::getpid()), __ATOMIC_RELAXED);
    control_store(word(kCtlSizeWords), words, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
  }

  bool open(const std::string &name, std::uint64_t chunk_count,
            std::uint64_t window, std::string &error) {
    std::uint64_t words = 0;
    if (!control_size_words(chunk_count, window, words)) {
      error = "invalid control geometry";
      return false;
    }
    const std::size_t bytes = static_cast<std::size_t>(words) * 8;
    const int fd = ::shm_open(name.c_str(), O_RDWR, 0);
    if (fd < 0) {
      error =
          std::string("shm_open failed: ") + large_compare::error_text(errno);
      return false;
    }
    struct stat info;
    bool ok = true;
    /* POSIX shm may round the backing size up to a page. The header check
     * below validates the logical extent, and the mapping uses `bytes`. */
    if (::fstat(fd, &info) != 0 ||
        static_cast<std::uint64_t>(info.st_size) < words * 8) {
      error = "control region is too small";
      ok = false;
    }
    void *base = nullptr;
    if (ok) {
      base = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (base == MAP_FAILED) {
        error = std::string("mmap failed: ") + large_compare::error_text(errno);
        ok = false;
        base = nullptr;
      }
    }
    ::close(fd);
    if (!ok) {
      return false;
    }
    close(false);
    name_ = name;
    base_ = static_cast<std::uint64_t *>(base);
    size_words_ = words;
    chunk_count_ = chunk_count;
    window_ = window;
    owner_ = false;
    if (control_load(word(kCtlMagic), __ATOMIC_ACQUIRE) != kControlMagic ||
        control_load(word(kCtlVersion), __ATOMIC_ACQUIRE) != kControlVersion ||
        control_load(word(kCtlChunkCount), __ATOMIC_ACQUIRE) != chunk_count ||
        control_load(word(kCtlWindow), __ATOMIC_ACQUIRE) != window ||
        control_load(word(kCtlSizeWords), __ATOMIC_ACQUIRE) != words) {
      error = "control region header mismatch";
      close(false);
      return false;
    }
    return true;
  }

  void close(bool unlink) {
    if (base_ != nullptr) {
      ::munmap(base_, static_cast<std::size_t>(size_words_) * 8);
      base_ = nullptr;
    }
    if (owner_ && unlink && !name_.empty()) {
      ::shm_unlink(name_.c_str());
    }
    owner_ = false;
    name_.clear();
    size_words_ = 0;
    chunk_count_ = 0;
    window_ = 0;
  }

  bool valid() const { return base_ != nullptr; }
  const std::string &name() const { return name_; }
  std::uint64_t chunk_count() const { return chunk_count_; }
  std::uint64_t window() const { return window_; }
  std::uint64_t supervisor_pid() const {
    return load(kCtlSupervisorPid, __ATOMIC_ACQUIRE);
  }

  std::uint64_t *word(std::size_t index) {
    return base_ == nullptr ? nullptr : base_ + index;
  }
  const std::uint64_t *word(std::size_t index) const {
    return base_ == nullptr ? nullptr : base_ + index;
  }

  std::uint64_t load(std::size_t index, int order = __ATOMIC_RELAXED) const {
    return control_load(word(index), order);
  }
  void store(std::size_t index, std::uint64_t value,
             int order = __ATOMIC_RELAXED) {
    control_store(word(index), value, order);
  }

  std::uint64_t *bitmap() { return word(kCtlFixedWords); }
  const std::uint64_t *bitmap() const { return word(kCtlFixedWords); }

  /* W-entry timestamp ring, indexed by chunk_index % window. */
  std::uint64_t *published() {
    return word(kCtlFixedWords + control_bitmap_words(chunk_count_));
  }
  const std::uint64_t *published() const {
    return word(kCtlFixedWords + control_bitmap_words(chunk_count_));
  }
  std::uint64_t *published_slot(std::uint64_t index) {
    return published() + (index % window_);
  }
  const std::uint64_t *published_slot(std::uint64_t index) const {
    return published() + (index % window_);
  }

  void mark_endpoint_ready(bool producer) {
    store(producer ? kCtlProducerEndpoint : kCtlConsumerEndpoint, 1,
          __ATOMIC_RELEASE);
  }

  bool endpoint_ready(bool producer) const {
    return load(producer ? kCtlProducerEndpoint : kCtlConsumerEndpoint,
                __ATOMIC_ACQUIRE) != 0;
  }

  bool wait_endpoint_ready(bool producer, std::uint64_t deadline_ns,
                           std::string &error) const {
    while (!endpoint_ready(producer)) {
      if (load(kCtlAbort, __ATOMIC_ACQUIRE) != 0) {
        error = "supervisor requested abort";
        return false;
      }
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      const std::uint64_t now =
          static_cast<std::uint64_t>(ts.tv_sec) * UINT64_C(1000000000) +
          static_cast<std::uint64_t>(ts.tv_nsec);
      if (now > deadline_ns) {
        error = "peer endpoint did not become ready";
        return false;
      }
      spin_pause();
    }
    return true;
  }

  void mark_ready(bool producer) {
    store(producer ? kCtlProducerReady : kCtlConsumerReady, 1,
          __ATOMIC_RELEASE);
  }

  bool producer_ready() const {
    return load(kCtlProducerReady, __ATOMIC_ACQUIRE) != 0;
  }
  bool consumer_ready() const {
    return load(kCtlConsumerReady, __ATOMIC_ACQUIRE) != 0;
  }
  bool both_ready() const { return producer_ready() && consumer_ready(); }

  void release_start(std::uint64_t start_ns) {
    store(kCtlStartNs, start_ns, __ATOMIC_RELAXED);
    store(kCtlStart, 1, __ATOMIC_RELEASE);
  }

  bool started() const { return load(kCtlStart, __ATOMIC_ACQUIRE) != 0; }
  std::uint64_t start_ns() const { return load(kCtlStartNs, __ATOMIC_ACQUIRE); }

  /* The producer records its own observation time; that is the timed origin. */
  void mark_worker_start(bool producer, std::uint64_t start_ns) {
    store(producer ? kCtlProducerStartNs : kCtlConsumerStartNs, start_ns,
          __ATOMIC_RELEASE);
  }
  std::uint64_t worker_start_ns(bool producer) const {
    return load(producer ? kCtlProducerStartNs : kCtlConsumerStartNs,
                __ATOMIC_ACQUIRE);
  }

  void request_abort() { store(kCtlAbort, 1, __ATOMIC_RELEASE); }
  bool abort_requested() const {
    return load(kCtlAbort, __ATOMIC_ACQUIRE) != 0;
  }

  /*
   * Each error word has exactly one writer: the producer writes the producer
   * word and the consumer writes the consumer word. The supervisor reports
   * its own failures in the result row instead of writing these fields.
   */

  void set_error(bool producer, const std::string &message) {
    const std::size_t base =
        producer ? kCtlProducerErrorText : kCtlConsumerErrorText;
    char *text = reinterpret_cast<char *>(word(base));
    if (text != nullptr) {
      std::memset(text, 0, kErrorTextBytes);
      std::strncpy(text, message.c_str(), kErrorTextBytes - 1);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    store(producer ? kCtlProducerError : kCtlConsumerError, 1,
          __ATOMIC_RELEASE);
  }

  bool has_error(bool producer) const {
    return load(producer ? kCtlProducerError : kCtlConsumerError,
                __ATOMIC_ACQUIRE) != 0;
  }

  std::string error_text(bool producer) const {
    const std::size_t base =
        producer ? kCtlProducerErrorText : kCtlConsumerErrorText;
    const char *text = reinterpret_cast<const char *>(word(base));
    if (text == nullptr) {
      return std::string();
    }
    char copy[kErrorTextBytes + 1];
    std::memcpy(copy, text, kErrorTextBytes);
    copy[kErrorTextBytes] = '\0';
    return std::string(copy);
  }

  void mark_done(bool producer, std::uint64_t done_ns) {
    store(producer ? kCtlProducerDoneNs : kCtlConsumerDoneNs, done_ns,
          __ATOMIC_RELEASE);
  }
  std::uint64_t done_ns(bool producer) const {
    return load(producer ? kCtlProducerDoneNs : kCtlConsumerDoneNs,
                __ATOMIC_ACQUIRE);
  }

  void set_bit(std::uint64_t index) {
    std::uint64_t *bits = bitmap();
    const std::uint64_t word_index = index / 64;
    const std::uint64_t mask = UINT64_C(1) << (index % 64);
    __atomic_fetch_or(bits + word_index, mask, __ATOMIC_RELAXED);
  }

  bool test_bit(std::uint64_t index) const {
    const std::uint64_t *bits = bitmap();
    const std::uint64_t word_index = index / 64;
    const std::uint64_t mask = UINT64_C(1) << (index % 64);
    return (control_load(bits + word_index, __ATOMIC_RELAXED) & mask) != 0;
  }

private:
  void move_from(control_region &other) noexcept {
    name_ = std::move(other.name_);
    base_ = other.base_;
    size_words_ = other.size_words_;
    chunk_count_ = other.chunk_count_;
    window_ = other.window_;
    owner_ = other.owner_;
    other.name_.clear();
    other.base_ = nullptr;
    other.size_words_ = 0;
    other.chunk_count_ = 0;
    other.window_ = 0;
    other.owner_ = false;
  }

  std::string name_;
  std::uint64_t *base_ = nullptr;
  std::uint64_t size_words_ = 0;
  std::uint64_t chunk_count_ = 0;
  std::uint64_t window_ = 0;
  bool owner_ = false;
};

} // namespace large_compare

#endif /* LARGE_COMPARE_COMMON_CONTROL_H */
