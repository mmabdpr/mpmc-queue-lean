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
#ifndef MPMC_SHM_HPP
#define MPMC_SHM_HPP

/*
 * C++17 RAII wrapper over the C shared-memory channel.
 *
 *   auto ch = mpmc::shm::channel::connect(
 *       "feed", {4096, 64, mpmc::shm::peers::same_uid});
 *   ch.try_send(src, len);
 *
 *   mpmc::shm::message msg;
 *   if (ch.try_recv(msg) == mpmc::shm::status::ok) {
 *     consume(msg.data(), msg.size());
 *   }
 *
 * The wrapper owns only the C handle. It uses the C ABI and adds no hot-path
 * allocation; connect and remove are cold paths.
 *
 * A channel must not be destroyed while a message received from it is alive,
 * and no operation may run concurrently with destruction. Move construction is
 * fine, but move assignment closes the destination's old handle; no other
 * operation or message may race a move or destruction. A send_with callback
 * must not move, move-assign, or destroy the channel that started it. A
 * send_with buffer is valid only during the callback; do not retain it. An
 * atomic live-message counter aborts on close with a live message in every
 * build; it does not make concurrent destruction safe.
 *
 * Fork: inherited handles are unusable; operations return status::forked.
 * See docs/concepts/shared-memory.md.
 */

#include "mpmc/shm.h" // IWYU pragma: export

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace mpmc::shm {

/* Mirrors mpmc_shm_status.  All values are part of the C ABI. */
// NOLINTNEXTLINE(performance-enum-size): C ABI-mirrored width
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
// NOLINTNEXTLINE(performance-enum-size): C ABI-mirrored width
enum class peers : std::uint32_t {
  none = MPMC_SHM_PEERS_NONE,
  same_uid = MPMC_SHM_PEERS_SAME_UID
};

/*
 * The compiled 16-byte atomic backend after the C library's runtime CPU gate.
 * This is an observation of the instruction sequence in use, not a claim of
 * lock-freedom, wait-freedom, or liveness.  The ARM64 LL/SC path is functional
 * and experimental.
 */
// NOLINTNEXTLINE(performance-enum-size): C ABI-mirrored width
enum class atomic_backend : int {
  unavailable = MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE,
  x86_64_cmpxchg16b = MPMC_SHM_ATOMIC_BACKEND_X86_64_CMPXCHG16B,
  arm64_lse = MPMC_SHM_ATOMIC_BACKEND_ARM64_LSE,
  arm64_llsc_experimental = MPMC_SHM_ATOMIC_BACKEND_ARM64_LLSC_EXPERIMENTAL
};

/* Reports the C library's backend observation; never throws. */
inline auto atomic_backend_class() noexcept -> atomic_backend {
  return static_cast<atomic_backend>(mpmc_shm_atomic_backend_class());
}

constexpr auto to_status(mpmc_shm_status code) noexcept -> status {
  return static_cast<status>(code);
}

constexpr auto to_c_status(status code) noexcept -> mpmc_shm_status {
  return static_cast<mpmc_shm_status>(code);
}

/* Static text for every status; never returns NULL. */
inline auto strerror(status code) noexcept -> const char * {
  return mpmc_shm_strerror(to_c_status(code));
}

/* Thrown by channel::connect; carries the C status. */
class error : public std::runtime_error {
public:
  explicit error(status code)
      : std::runtime_error(mpmc_shm_strerror(to_c_status(code))), code_(code) {}

  [[nodiscard]] auto code() const noexcept -> status { return code_; }

private:
  status code_;
};

/* 128-bit channel generation nonce. */
struct nonce {
  std::uint64_t lo = 0;
  std::uint64_t hi = 0;
};

inline auto operator==(const nonce &left, const nonce &right) noexcept -> bool {
  return left.lo == right.lo && left.hi == right.hi;
}

inline auto operator!=(const nonce &left, const nonce &right) noexcept -> bool {
  return !(left == right);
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

inline auto live_count_new() -> std::unique_ptr<live_count> {
  return std::make_unique<live_count>();
}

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
    (void)std::fputs("mpmc::shm: channel closed with a live message\n", stderr);
    std::abort();
  }
}

/* Copy and NUL-terminate a public name.  Rejects empty, oversized, and
 * embedded-NUL views so the C layer never sees a truncated name. */
inline auto copy_name(std::string_view name, char *out,
                      std::size_t capacity) noexcept -> bool {
  if (name.empty() || name.size() >= capacity) {
    return false;
  }
  for (const char character : name) {
    if (character == '\0') {
      return false;
    }
  }
  std::memcpy(out, name.data(), name.size());
  *std::next(out, static_cast<std::ptrdiff_t>(name.size())) = '\0';
  return true;
}

} // namespace detail

/*
 * A received message.  Move-only; the destructor releases the slot exactly
 * once.  The message holds the stable C handle, not the movable channel
 * object, so it may still be used after the channel object is move-constructed
 * (but not after move assignment into it or destruction).  An inherited view
 * is not usable after fork.
 */
class message {
public:
  message() noexcept = default;

  ~message() { reset(); }

  message(const message &) = delete;
  auto operator=(const message &) -> message & = delete;

  message(message &&other) noexcept : raw_(other.raw_), live_(other.live_) {
    other.raw_ = mpmc_shm_message{};
    other.live_ = nullptr;
  }

  auto operator=(message &&other) noexcept -> message & {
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
  [[nodiscard]] auto valid() const noexcept -> bool {
    return raw_.owner != nullptr;
  }

  /* Non-NULL for a valid message, including a zero-length one. */
  [[nodiscard]] auto data() const noexcept -> const std::uint8_t * {
    return raw_.data;
  }

  [[nodiscard]] auto size() const noexcept -> std::uint64_t { return raw_.len; }

  [[nodiscard]] auto empty() const noexcept -> bool { return raw_.len == 0; }

  auto operator[](std::uint64_t index) const noexcept -> const std::uint8_t & {
    return *std::next(raw_.data, static_cast<std::ptrdiff_t>(index));
  }

  [[nodiscard]] auto begin() const noexcept -> const std::uint8_t * {
    return raw_.data;
  }

  [[nodiscard]] auto end() const noexcept -> const std::uint8_t * {
    return raw_.data == nullptr
               ? nullptr
               : std::next(raw_.data, static_cast<std::ptrdiff_t>(raw_.len));
  }

  /*
   * Release the slot and return the C status. The token is consumed even when
   * recycling fails, so the message is reset either way. A failed release
   * leaks the slot for that generation; the caller must fail the run.
   */
  auto release() noexcept -> status {
    if (raw_.owner == nullptr) {
      return status::invalid;
    }
    const status result = to_status(mpmc_shm_release(raw_.owner, &raw_));
    detail::live_count_release(live_);
    raw_ = mpmc_shm_message{};
    live_ = nullptr;
    return result;
  }

  /*
   * Requeue the message as a new publication event without copying its
   * payload. One-shot, like release(): an accepted path consumes the token and
   * clears the message, including a failed requeue that abandons the slot.
   * Success returns status::ok and the message may be observed again by any
   * consumer; external side effects must therefore be idempotent or
   * deduplicated. Returns status::invalid for a default-constructed or
   * moved-from message.
   */
  auto requeue() noexcept -> status {
    if (raw_.owner == nullptr) {
      return status::invalid;
    }
    const status result = to_status(mpmc_shm_requeue(raw_.owner, &raw_));
    detail::live_count_release(live_);
    raw_ = mpmc_shm_message{};
    live_ = nullptr;
    return result;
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
      (void)release();
    }
  }

  mpmc_shm_message raw_{};
  detail::live_count *live_ = nullptr;
};

/*
 * A move-only channel handle.  connect throws error on failure; callers must
 * pass config{..., trust = peers::same_uid}.  Non-blocking operations return
 * status and do not throw.  See the lifetime rules above.
 */
class channel {
public:
  static auto connect(std::string_view name, config cfg) -> channel {
    std::array<char, MPMC_SHM_NAME_MAX + 1> c_name{};
    if (!detail::copy_name(name, c_name.data(), c_name.size())) {
      throw error(status::invalid_name);
    }

    auto live = detail::live_count_new();

    mpmc_shm_config shm_config{};
    shm_config.size = static_cast<std::uint32_t>(sizeof(shm_config));
    shm_config.slots = cfg.slots;
    shm_config.slot_size = cfg.slot_size;
    shm_config.peers = static_cast<std::uint32_t>(cfg.trust);

    mpmc_shm_status error_status = MPMC_SHM_INVALID;
    mpmc_shm *handle =
        mpmc_shm_connect(c_name.data(), &shm_config, &error_status);
    if (handle == nullptr) {
      throw error(to_status(error_status));
    }
    return {handle, std::move(live)};
  }

  /*
   * Mark a channel for retirement.  Safe to call without a handle.  Returns
   * status::ok when marked, status::not_found when no object exists.
   */
  static auto remove(std::string_view name) noexcept -> status {
    std::array<char, MPMC_SHM_NAME_MAX + 1> c_name{};
    if (!detail::copy_name(name, c_name.data(), c_name.size())) {
      return status::invalid_name;
    }
    return to_status(mpmc_shm_remove(c_name.data(), nullptr));
  }

  /*
   * Mark or unlink only the generation named by `expected`.  A different
   * generation returns status::mismatch and is left untouched; a missing name
   * returns status::not_found.  This fences cooperating supervisors; it is not
   * a defense against an external unlink-and-replace race.
   */
  static auto remove_if_generation(std::string_view name,
                                   nonce expected) noexcept -> status {
    std::array<char, MPMC_SHM_NAME_MAX + 1> c_name{};
    if (!detail::copy_name(name, c_name.data(), c_name.size())) {
      return status::invalid_name;
    }
    mpmc_shm_nonce c_nonce{};
    c_nonce.lo = expected.lo;
    c_nonce.hi = expected.hi;
    return to_status(
        mpmc_shm_remove_if_generation(c_name.data(), c_nonce, nullptr));
  }

  ~channel() { reset(); }

  channel(const channel &) = delete;
  auto operator=(const channel &) -> channel & = delete;

  channel(channel &&other) noexcept
      : handle_(other.handle_), live_(std::move(other.live_)) {
    other.handle_ = nullptr;
    other.live_ = nullptr;
  }

  auto operator=(channel &&other) noexcept -> channel & {
    if (this != &other) {
      reset();
      handle_ = other.handle_;
      live_ = std::move(other.live_);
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
  static auto recover(std::string_view name) noexcept -> status {
    std::array<char, MPMC_SHM_NAME_MAX + 1> c_name{};
    if (!detail::copy_name(name, c_name.data(), c_name.size())) {
      return status::invalid_name;
    }
    return to_status(mpmc_shm_recover(c_name.data(), nullptr));
  }

  /* Informational getters; zero for a moved-from channel. */
  [[nodiscard]] auto capacity() const noexcept -> std::uint64_t {
    return mpmc_shm_capacity(handle_);
  }

  [[nodiscard]] auto slot_size() const noexcept -> std::uint64_t {
    return mpmc_shm_slot_size(handle_);
  }

  [[nodiscard]] auto generation() const noexcept -> nonce {
    const mpmc_shm_nonce generation = mpmc_shm_generation(handle_);
    return nonce{generation.lo, generation.hi};
  }

  /* One copy; never throws.  NULL/0 is a valid empty message. */
  auto try_send(const void *data, std::uint64_t len) noexcept -> status {
    return to_status(mpmc_shm_send(handle_, data, len));
  }

  auto try_send(std::string_view data) noexcept -> status {
    return try_send(data.data(), static_cast<std::uint64_t>(data.size()));
  }

  /*
   * Zero-copy send.  Reserves a slot, calls fn(buffer, capacity), and
   * publishes the returned length.  The callback may see stale but
   * initialized bytes, must write only up to `capacity`, and must not retain
   * the buffer after return.
   *
   * If fn throws, the reservation is cancelled and the exception is
   * rethrown.  If the returned length exceeds the capacity, the reservation
   * is cancelled and std::length_error is thrown.  A reserve failure is
   * returned as a status without calling fn.
   */
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the callback is intentionally invoked as an lvalue, matching the documented call contract
  template <typename F> auto send_with(F &&callback) -> status {
    /* Capture the stable C handle.  The callback must not close, move,
     * move-assign, or destroy the channel.  publish/cancel still target the
     * reservation's original handle. */
    mpmc_shm *handle = handle_;
    if (handle == nullptr) {
      return status::invalid;
    }

    void *buffer = nullptr;
    std::uint64_t capacity = 0;
    mpmc_shm_ticket ticket{};
    const status reserved =
        to_status(mpmc_shm_try_reserve(handle, &buffer, &capacity, &ticket));
    if (reserved != status::ok) {
      return reserved;
    }

    std::uint64_t len = 0;
    try {
      len = static_cast<std::uint64_t>(
          callback(static_cast<std::uint8_t *>(buffer), capacity));
    } catch (...) {
      (void)mpmc_shm_cancel(handle, &ticket);
      throw;
    }

    if (len > capacity) {
      (void)mpmc_shm_cancel(handle, &ticket);
      throw std::length_error(
          "mpmc::shm::send_with: message exceeds slot capacity");
    }

    const mpmc_shm_status published = mpmc_shm_publish(handle, &ticket, len);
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
  auto try_recv(message &out) noexcept -> status {
    if (out.valid() || handle_ == nullptr) {
      return status::invalid;
    }
    mpmc_shm_message raw{};
    const status received = to_status(mpmc_shm_try_recv(handle_, &raw));
    if (received == status::ok) {
      out.adopt(raw, live_.get());
    }
    return received;
  }

private:
  channel(mpmc_shm *handle, std::unique_ptr<detail::live_count> live) noexcept
      : handle_(handle), live_(std::move(live)) {}

  void reset() noexcept {
    if (handle_ != nullptr) {
      detail::live_count_check_closed(live_.get());
      mpmc_shm_close(handle_);
    }
    live_.reset();
    handle_ = nullptr;
  }

  mpmc_shm *handle_ = nullptr;
  std::unique_ptr<detail::live_count> live_;
};

} // namespace mpmc::shm

#endif /* MPMC_SHM_HPP */
