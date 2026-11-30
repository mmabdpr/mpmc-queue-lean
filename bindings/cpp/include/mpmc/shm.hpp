/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
#ifndef MPMC_SHM_HPP
#define MPMC_SHM_HPP

/*
 * Header-only C++17 RAII wrapper over the C shared-memory channel API.
 *
 *   mpmc::shm::channel ch = mpmc::shm::channel::connect(
 *       "feed", {4096, 64, mpmc::shm::peers::same_uid});
 *   ch.try_send(src, len);
 *
 *   ch.send_with([&](std::uint8_t *buf, std::uint64_t cap) -> std::uint64_t {
 *     if (len > cap) throw std::length_error("too large");
 *     std::memcpy(buf, src, len);
 *     return len;
 *   });
 *
 *   mpmc::shm::message msg;
 *   switch (ch.try_recv(msg)) {
 *     case mpmc::shm::status::ok: consume(msg.data(), msg.size()); break;
 *     case mpmc::shm::status::empty: break;
 *     default: handle_error();
 *   }
 *
 * The wrapper owns only the C handle; no C++ object is placed in shared
 * memory.  It uses the C ABI exclusively and adds no allocation to the hot
 * path.  Connect and remove are cold paths.
 *
 * Lifetime rules:
 *
 *  - The C API permits closing with an outstanding token, abandoning it with
 *    a slot leak.  This C++ wrapper is stricter: a channel must not be
 *    destroyed while a message received from it is still alive, and no
 *    operation may run concurrently with destruction.  A message that
 *    outlives its channel is a documented use-after-free.  An
 *    outstanding-message counter turns the close-with-live-message mistake
 *    into an immediate abort in every build; it adds an atomic pair per
 *    received message and no hot-path allocation.
 *  - Message release is exactly once and is performed by the destructor.
 *  - The same-UID peer contract applies: a malicious or protocol-breaking
 *    same-UID process is outside the safety guarantee.
 *
 * Fork: an inherited handle is not usable in a child; operations return
 * status::forked and the child should close the inherited handle and connect
 * again, or exec/_exit.  The wrapper does not change that contract.
 */

#include "mpmc/shm.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>

namespace mpmc::shm {

/* Mirrors mpmc_shm_status.  All values are part of the C ABI. */
enum class status : int {
  ok = MPMC_SHM_OK,
  empty = MPMC_SHM_EMPTY,
  no_buffer = MPMC_SHM_NO_BUFFER,
  too_large = MPMC_SHM_TOO_LARGE,
  exhausted = MPMC_SHM_EXHAUSTED,
  removed = MPMC_SHM_REMOVED,
  corrupt = MPMC_SHM_CORRUPT,
  forked = MPMC_SHM_FORKED,
  invalid = MPMC_SHM_INVALID,
  invalid_name = MPMC_SHM_INVALID_NAME,
  invalid_config = MPMC_SHM_INVALID_CONFIG,
  trust_not_declared = MPMC_SHM_TRUST_NOT_DECLARED,
  timeout = MPMC_SHM_TIMEOUT,
  busy = MPMC_SHM_BUSY,
  mismatch = MPMC_SHM_MISMATCH,
  version_mismatch = MPMC_SHM_VERSION_MISMATCH,
  permission = MPMC_SHM_PERMISSION,
  io = MPMC_SHM_IO,
  unsupported = MPMC_SHM_UNSUPPORTED,
  no_space = MPMC_SHM_NO_SPACE,
  not_found = MPMC_SHM_NOT_FOUND,
  name_collision = MPMC_SHM_NAME_COLLISION
};

/* The caller must explicitly opt in to the same-UID peer contract. */
enum class peers : std::uint32_t {
  none = MPMC_SHM_PEERS_NONE,
  same_uid = MPMC_SHM_PEERS_SAME_UID
};

inline constexpr status to_status(mpmc_shm_status code) noexcept {
  return static_cast<status>(code);
}

inline constexpr mpmc_shm_status to_c_status(status code) noexcept {
  return static_cast<mpmc_shm_status>(code);
}

/* Static text for every status; never returns NULL. */
inline const char *strerror(status code) noexcept {
  return mpmc_shm_strerror(to_c_status(code));
}

/* Thrown by channel::connect; carries the C status. */
class error : public std::runtime_error {
 public:
  explicit error(status code)
      : std::runtime_error(mpmc_shm_strerror(to_c_status(code))), code_(code) {}

  status code() const noexcept { return code_; }

 private:
  status code_;
};

/* 128-bit channel generation nonce. */
struct nonce {
  std::uint64_t lo = 0;
  std::uint64_t hi = 0;
};

inline bool operator==(const nonce &a, const nonce &b) noexcept {
  return a.lo == b.lo && a.hi == b.hi;
}

inline bool operator!=(const nonce &a, const nonce &b) noexcept {
  return !(a == b);
}

/*
 * Channel geometry and trust declaration.  Aggregate-initialized in the
 * design order:
 *
 *   mpmc::shm::config cfg{4096, 64, mpmc::shm::peers::same_uid};
 */
struct config {
  std::uint64_t slots;
  std::uint64_t slot_size;
  peers trust;
};

class channel;

namespace detail {

/*
 * Outstanding-message counter.  It is allocated on the cold connect path and
 * shared by a channel and every message received from it.  The policy is
 * deliberately identical in every translation unit: inline functions whose
 * bodies depend on NDEBUG would violate the ODR when debug and release objects
 * are linked together.
 */
struct live_count {
  std::atomic<std::int64_t> outstanding{0};
};

inline live_count *live_count_new() { return new live_count(); }

inline void live_count_delete(live_count *count) noexcept { delete count; }

inline void live_count_acquire(live_count *count) noexcept {
  if (count != nullptr) {
    count->outstanding.fetch_add(1, std::memory_order_relaxed);
  }
}

inline void live_count_release(live_count *count) noexcept {
  if (count != nullptr) {
    count->outstanding.fetch_sub(1, std::memory_order_relaxed);
  }
}

inline void live_count_check_closed(const live_count *count) noexcept {
  if (count != nullptr &&
      count->outstanding.load(std::memory_order_relaxed) != 0) {
    std::fputs("mpmc::shm: channel closed with a live message\n", stderr);
    std::abort();
  }
}

/* Copy and NUL-terminate a public name.  Rejects empty, oversized, and
 * embedded-NUL views so the C layer never sees a truncated name. */
inline bool copy_name(std::string_view name, char *out,
                      std::size_t capacity) noexcept {
  if (name.empty() || name.size() >= capacity) {
    return false;
  }
  for (std::size_t i = 0; i < name.size(); ++i) {
    if (name[i] == '\0') {
      return false;
    }
  }
  std::memcpy(out, name.data(), name.size());
  out[name.size()] = '\0';
  return true;
}

} // namespace detail

/*
 * A received message.  Move-only; the destructor releases the slot exactly
 * once.  The message holds the stable C handle, not the movable channel
 * object, so it may still be used after the channel object is moved (but not
 * after it is destroyed).
 */
class message {
 public:
  message() noexcept = default;

  ~message() { reset(); }

  message(const message &) = delete;
  message &operator=(const message &) = delete;

  message(message &&other) noexcept : raw_(other.raw_), live_(other.live_) {
    other.raw_ = mpmc_shm_message{};
    other.live_ = nullptr;
  }

  message &operator=(message &&other) noexcept {
    if (this != &other) {
      reset();
      raw_ = other.raw_;
      live_ = other.live_;
      other.raw_ = mpmc_shm_message{};
      other.live_ = nullptr;
    }
    return *this;
  }

  /* False for a default-constructed or moved-from message. */
  bool valid() const noexcept { return raw_.owner != nullptr; }

  /* Non-NULL for a valid message, including a zero-length one. */
  const std::uint8_t *data() const noexcept { return raw_.data; }

  std::uint64_t size() const noexcept { return raw_.len; }

  bool empty() const noexcept { return raw_.len == 0; }

  const std::uint8_t &operator[](std::uint64_t index) const noexcept {
    return raw_.data[index];
  }

  const std::uint8_t *begin() const noexcept { return raw_.data; }

  const std::uint8_t *end() const noexcept {
    return raw_.data == nullptr ? nullptr : raw_.data + raw_.len;
  }

 private:
  friend class channel;

  void adopt(const mpmc_shm_message &raw, detail::live_count *live) noexcept {
    raw_ = raw;
    live_ = live;
    detail::live_count_acquire(live_);
  }

  void reset() noexcept {
    if (raw_.owner != nullptr) {
      (void)mpmc_shm_release(raw_.owner, &raw_);
      detail::live_count_release(live_);
      raw_ = mpmc_shm_message{};
      live_ = nullptr;
    }
  }

  mpmc_shm_message raw_{};
  detail::live_count *live_ = nullptr;
};

/*
 * A move-only channel handle.  connect throws error on failure; the
 * non-blocking operations return status and do not throw.
 */
class channel {
 public:
  static channel connect(std::string_view name, config cfg) {
    char c_name[MPMC_SHM_NAME_MAX + 1];
    if (!detail::copy_name(name, c_name, sizeof(c_name))) {
      throw error(status::invalid_name);
    }

    detail::live_count *live = detail::live_count_new();

    mpmc_shm_config c{};
    c.size = static_cast<std::uint32_t>(sizeof(c));
    c.slots = cfg.slots;
    c.slot_size = cfg.slot_size;
    c.peers = static_cast<std::uint32_t>(cfg.trust);

    mpmc_shm_status error_status = MPMC_SHM_INVALID;
    mpmc_shm *handle = mpmc_shm_connect(c_name, &c, &error_status);
    if (handle == nullptr) {
      detail::live_count_delete(live);
      throw error(to_status(error_status));
    }
    return channel(handle, live);
  }

  /*
   * Mark a channel for retirement.  Safe to call without a handle.  Returns
   * status::ok when marked, status::not_found when no object exists.
   */
  static status remove(std::string_view name) noexcept {
    char c_name[MPMC_SHM_NAME_MAX + 1];
    if (!detail::copy_name(name, c_name, sizeof(c_name))) {
      return status::invalid_name;
    }
    return to_status(mpmc_shm_remove(c_name, nullptr));
  }

  ~channel() { reset(); }

  channel(const channel &) = delete;
  channel &operator=(const channel &) = delete;

  channel(channel &&other) noexcept
      : handle_(other.handle_), live_(other.live_) {
    other.handle_ = nullptr;
    other.live_ = nullptr;
  }

  channel &operator=(channel &&other) noexcept {
    if (this != &other) {
      reset();
      handle_ = other.handle_;
      live_ = other.live_;
      other.handle_ = nullptr;
      other.live_ = nullptr;
    }
    return *this;
  }

  /*
   * Explicitly recover a creator that died after publishing the object-bound
   * witness but before committing the ownership prefix.  Only a pre-prefix
   * object whose witness and .live record match this channel is unlinked; a
   * missing/foreign/mismatched witness is rejected, and an authenticated
   * generation must be removed with remove().  Returns not_found when no
   * object exists.
   */
  static status recover(std::string_view name) noexcept {
    char c_name[MPMC_SHM_NAME_MAX + 1];
    if (!detail::copy_name(name, c_name, sizeof(c_name))) {
      return status::invalid_name;
    }
    return to_status(mpmc_shm_recover(c_name, nullptr));
  }

  /* Informational getters; zero for a moved-from channel. */
  std::uint64_t capacity() const noexcept {
    return mpmc_shm_capacity(handle_);
  }

  std::uint64_t slot_size() const noexcept {
    return mpmc_shm_slot_size(handle_);
  }

  nonce generation() const noexcept {
    mpmc_shm_nonce n = mpmc_shm_generation(handle_);
    return nonce{n.lo, n.hi};
  }

  /* One copy; never throws.  NULL/0 is a valid empty message. */
  status try_send(const void *data, std::uint64_t len) noexcept {
    return to_status(mpmc_shm_send(handle_, data, len));
  }

  status try_send(std::string_view data) noexcept {
    return try_send(data.data(), static_cast<std::uint64_t>(data.size()));
  }

  /*
   * Zero-copy send.  Reserves a slot, calls fn(buffer, capacity), and
   * publishes the returned length.  The callback may see stale but
   * initialized bytes and must write only up to `capacity`.
   *
   * If fn throws, the reservation is cancelled and the exception is
   * rethrown.  If the returned length exceeds the capacity, the reservation
   * is cancelled and std::length_error is thrown.  A reserve failure is
   * returned as a status without calling fn.
   */
  template <typename F> status send_with(F &&fn) {
    /* Capture the stable C handle.  The callback must not close or destroy the
     * channel, but it may move the wrapper; publish/cancel still target the
     * reservation's original handle. */
    mpmc_shm *handle = handle_;
    if (handle == nullptr) {
      return status::invalid;
    }

    void *buffer = nullptr;
    std::uint64_t capacity = 0;
    mpmc_shm_ticket ticket{};
    status reserved =
        to_status(mpmc_shm_try_reserve(handle, &buffer, &capacity, &ticket));
    if (reserved != status::ok) {
      return reserved;
    }

    std::uint64_t len = 0;
    try {
      len = static_cast<std::uint64_t>(
          fn(static_cast<std::uint8_t *>(buffer), capacity));
    } catch (...) {
      (void)mpmc_shm_cancel(handle, &ticket);
      throw;
    }

    if (len > capacity) {
      (void)mpmc_shm_cancel(handle, &ticket);
      throw std::length_error(
          "mpmc::shm::send_with: message exceeds slot capacity");
    }

    mpmc_shm_status published = mpmc_shm_publish(handle, &ticket, len);
    if (published != MPMC_SHM_OK && ticket.owner != nullptr) {
      /* publish consumes the ticket except on an invalid/forked entry; make
       * sure a still-owned reservation is not leaked. */
      (void)mpmc_shm_cancel(handle, &ticket);
    }
    return to_status(published);
  }

  /*
   * Receive the next message.  Returns status::invalid without modifying
   * `out` when `out` already owns a message.  On success `out` releases its
   * slot on destruction.
   */
  status try_recv(message &out) noexcept {
    if (out.valid() || handle_ == nullptr) {
      return status::invalid;
    }
    mpmc_shm_message raw{};
    status received = to_status(mpmc_shm_try_recv(handle_, &raw));
    if (received == status::ok) {
      out.adopt(raw, live_);
    }
    return received;
  }

 private:
  channel(mpmc_shm *handle, detail::live_count *live) noexcept
      : handle_(handle), live_(live) {}

  void reset() noexcept {
    if (handle_ != nullptr) {
      detail::live_count_check_closed(live_);
      mpmc_shm_close(handle_);
    }
    detail::live_count_delete(live_);
    handle_ = nullptr;
    live_ = nullptr;
  }

  mpmc_shm *handle_ = nullptr;
  detail::live_count *live_ = nullptr;
};

} // namespace mpmc::shm

#endif /* MPMC_SHM_HPP */
