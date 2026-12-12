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
#ifndef MPMC_SHM_FLUENT_HPP
#define MPMC_SHM_FLUENT_HPP

#if !defined(__cplusplus) || __cplusplus < 202002L
#error "mpmc/shm_fluent.hpp requires C++20"
#endif

/*
 * C++20 fluent consumer façade with no public payload-pointer accessor over the
 * C shared-memory channel.
 *
 *   namespace fluent = mpmc::shm::fluent;
 *   auto ch = fluent::channel::connect(
 *       "feed", {4096, 64, mpmc::shm::peers::same_uid});
 *
 *   auto result = ch.consume()
 *                     .keep_if_length_at_least(1)
 *                     .take(5)
 *                     .for_each_borrowed([](fluent::borrow_ref &b) {
 *                       (void)b.at(0);
 *                       return fluent::flow::next;
 *                     });
 *
 * The transport does not copy a payload on receive.  A terminal reads
 * published bytes in place through the scalar, bounds-checked surface of
 * borrow_ref.  The public surface deliberately has no data(), span(),
 * string_view, begin(), end(), iterator, pointer, or reference-returning
 * access.
 *
 * Safety boundary:
 *   - The library performs no payload copy and takes no lock on the receive
 *     path.  A terminal owns each native message token until it disposes it.
 *   - borrow_ref is a non-copyable, non-movable view valid only while the
 *     terminal holds the message.  The C++ type system cannot prevent a
 *     callback from storing &borrow_ref or a reference to it; using that
 *     reference after its lifetime is undefined behavior.  pin() is the
 *     supported retention mechanism.
 *   - borrow_ref's destructor is private: a callback cannot end the object's
 *     lifetime early.  The terminal is its only owner.
 *   - pinned_borrow is move-only and owns the message token plus a reference
 *     to the fluent channel state.  It is explicitly retained; release() is
 *     idempotent and noexcept, and the destructor releases best-effort.
 *   - The wrapper makes at most one native recycle attempt for each token it
 *     still owns: on normal return, callback error, and unwind, or the token
 *     is transferred once by pin().  A failed release consumes the token and
 *     may leak the slot for that generation; it is counted and never retried.
 *     A fork-abandoned token is counted as an abandoned cleanup.
 *
 * Fork:
 *   - The C layer owns the authoritative process fork epoch.  The fluent
 *     state reads mpmc_shm_fork_epoch(); if registration failed, connect
 *     returns unsupported before creating a handle.  An inherited handle
 *     fails closed for disposition.
 *   - A callback must not fork.  Read methods do not consult the epoch, so do
 *     not read an inherited view; it may observe inherited, reused, or torn
 *     bytes.  If a callback forks, pin() fails and the terminal normally
 *     reports forked, unless a stop check returns stopped first.
 *     pinned_borrow::valid() reports the fork.  The child abandons its local
 *     token and never recycles it.  A new connect in a single-threaded child
 *     is allowed.
 *   - The C token is process-scoped: it checks the originating handle, slot,
 *     and fork epoch, never a thread id.  A distinct pinned_borrow may be
 *     moved, released, or destroyed on another thread of the same process
 *     when that object is not used concurrently and the handle is not
 *     concurrently closed.  The shared state defers close.
 *
 * A channel object and a recipe object are not synchronized.  Do not move or
 * destroy the same channel object concurrently with consume()/a terminal call
 * on that object.  A terminal copies or moves its immutable plan into a local
 * before running user code, so resetting or reassigning the recipe from a
 * callback cannot change the handle used for release.
 *
 * Empty payloads are delivered.  A keep_if_* condition is destructive: a
 * rejected message is released and is not available to any other consumer.
 * take(n) counts messages that pass the keep_if_* conditions; take(0) performs
 * no receive.  attempt_budget(n) bounds receive calls, including rejected and
 * empty scans.  Empty is an observation: a blocking terminal backs off, while
 * a try_ terminal returns.
 *
 * A disposition terminal reads through a disposition_borrow, which has the
 * scalar borrow_ref surface but no pin() and no conversion to borrow_ref.  The
 * view ends before exactly one native disposition: ack releases and continues,
 * ack_and_stop releases and stops, and requeue republishes the same payload as
 * a new event and stops.  Requeue success may duplicate external side effects;
 * a failed requeue is counted as a cleanup failure and is never retried as a
 * release.  recipe::deadline/timeout bound the wait at attempt boundaries and
 * never preempt an in-flight callback.
 *
 * The C++17 mpmc/shm.hpp raw wrapper is unchanged.  Do not destroy a raw
 * wrapper handle concurrently with a fluent operation on the same named
 * channel; they are separate handles and separate lifetimes.
 */

#include "mpmc/shm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace mpmc::shm::fluent {

using status = mpmc::shm::status;
using config = mpmc::shm::config;
using nonce = mpmc::shm::nonce;
using peers = mpmc::shm::peers;
using atomic_backend = mpmc::shm::atomic_backend;

/* Observation of the C library's compiled backend, not a progress claim. */
inline auto atomic_backend_class() noexcept -> atomic_backend {
  return mpmc::shm::atomic_backend_class();
}

/* Action result.  next continues the terminal; stop ends it after the
 * current action and release. */
// NOLINTNEXTLINE(performance-enum-size): public C++ ABI width
enum class flow : int { next, stop };

/* Disposition requested by an action in a disposition terminal.  The borrow
 * scope ends before exactly one native disposition is attempted: ack releases
 * and continues, ack_and_stop releases and stops, and requeue republishes the
 * same payload as a new event and stops.  Requeue may duplicate external side
 * effects, so callers must make them idempotent or deduplicate. */
// NOLINTNEXTLINE(performance-enum-size): public C++ ABI width
enum class disposition : int { ack, ack_and_stop, requeue };

/* Portable cancellation state.  The token owns a reference to the flag, so a
 * copied recipe or token cannot dangle even if the source is destroyed.
 * stop_possible() only reports whether the token has state; it remains true
 * after the last source is gone.  The flag is polled for cancellation and
 * publishes no other data. */
class stop_source;
class stop_token {
public:
  stop_token() noexcept = default;

  [[nodiscard]] auto stop_possible() const noexcept -> bool {
    return static_cast<bool>(state_);
  }

  [[nodiscard]] auto stop_requested() const noexcept -> bool {
    return state_ && state_->load(std::memory_order_acquire);
  }

private:
  friend class stop_source;

  explicit stop_token(std::shared_ptr<const std::atomic<bool>> state) noexcept
      : state_(std::move(state)) {}

  std::shared_ptr<const std::atomic<bool>> state_;
};

class stop_source {
public:
  stop_source() : state_(std::make_shared<std::atomic<bool>>(false)) {}

  [[nodiscard]] auto get_token() const noexcept -> stop_token {
    return stop_token(state_);
  }

  void request_stop() noexcept {
    if (state_) {
      state_->store(true, std::memory_order_release);
    }
  }

  [[nodiscard]] auto stop_requested() const noexcept -> bool {
    return state_ && state_->load(std::memory_order_acquire);
  }

private:
  std::shared_ptr<std::atomic<bool>> state_;
};

/* Terminal outcome.  Non-fatal observations are completed/stopped/budget/
 * empty/timed_out/requeued and removed.  Removed is an observation, not a
 * global end-of-stream.  Requeued means the current message was published
 * again and the terminal stopped. */
// NOLINTNEXTLINE(performance-enum-size): public C++ ABI width
enum class drain_status : int {
  completed = 0,
  stopped,
  attempt_budget,
  empty,
  removed,
  corrupt,
  forked,
  exhausted,
  cleanup_failure,
  invalid,
  timed_out,
  requeued
};

struct [[nodiscard]] drain_result {
  drain_status status = drain_status::invalid;
  /* One per receive call, including rejected and empty scans. */
  std::uint64_t attempts = 0;
  /* Successful C receives. */
  std::uint64_t receives = 0;
  /* keep_if_* conditions passed and the action was invoked. */
  std::uint64_t matches = 0;
  /* Successful terminal releases; explicit pinned release() is separate. */
  std::uint64_t releases = 0;
  /* Failed or fork-abandoned terminal dispositions; a failed native release
   * stops the terminal.  On a normal return, receives == releases + requeues +
   * transfers + cleanup_failures. */
  std::uint64_t cleanup_failures = 0;
  /* One-shot pin transfers; the terminal did not release those tokens. */
  std::uint64_t transfers = 0;
  /* Separate primary statuses: a corrupt receive followed by a release
   * failure keeps both. */
  mpmc::shm::status receive_status = mpmc::shm::status::ok;
  mpmc::shm::status release_status = mpmc::shm::status::ok;
  bool take_satisfied = false;
  /* Successful terminal requeues; those tokens were not released.  Appended
   * after the legacy fields so existing aggregate initializers keep their
   * positional meaning. */
  std::uint64_t requeues = 0;
  mpmc::shm::status requeue_status = mpmc::shm::status::ok;

  /* Empty, a satisfied take, a stop, an attempt-budget end, a deadline, a
   * requeue, and a removed observation are not faults. */
  [[nodiscard]] auto ok() const noexcept -> bool {
    return status == drain_status::completed ||
           status == drain_status::stopped ||
           status == drain_status::attempt_budget ||
           status == drain_status::empty || status == drain_status::removed ||
           status == drain_status::timed_out ||
           status == drain_status::requeued;
  }
};

namespace detail {

inline constexpr unsigned kBitsPerByte = 8U;
inline constexpr unsigned kByteMask = 0xffU;
inline constexpr std::size_t kCrcTableEntries = 256;
inline constexpr unsigned kCrcBitsPerByte = 8U;
inline constexpr std::size_t kCacheLineBytes = 64;
inline constexpr unsigned kYieldSpins = 64;

template <std::integral T>
constexpr auto byteswap_integral(T value) noexcept -> T {
  static_assert(!std::is_same_v<T, bool>, "bool is not a valid byte-swap type");
  using unsigned_type = std::make_unsigned_t<T>;
  auto source = static_cast<unsigned_type>(value);
  unsigned_type result = 0;
  for (std::size_t i = 0; i < sizeof(unsigned_type); ++i) {
    result = static_cast<unsigned_type>((result << kBitsPerByte) |
                                        (source & kByteMask));
    source = static_cast<unsigned_type>(source >> kBitsPerByte);
  }
  return static_cast<T>(result);
}

inline auto byte_value(std::byte value) noexcept -> std::uint8_t {
  return std::to_integer<std::uint8_t>(value);
}

inline auto hash_bytes(const std::byte *data,
                       std::size_t size) noexcept -> std::uint64_t {
  /* FNV-1a 64-bit. */
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT64_C
  std::uint64_t hash = UINT64_C(0xcbf29ce484222325);
  for (const std::byte byte : std::span<const std::byte>(data, size)) {
    hash ^= byte_value(byte);
    hash *= UINT64_C(0x100000001b3);
  }
  return hash;
}

constexpr auto
make_crc_table() noexcept -> std::array<std::uint32_t, kCrcTableEntries> {
  std::array<std::uint32_t, kCrcTableEntries> table{};
  for (std::uint32_t index = 0; index < kCrcTableEntries; ++index) {
    std::uint32_t value = index;
    for (unsigned bit = 0; bit < kCrcBitsPerByte; ++bit) {
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT32_C
      const std::uint32_t mask = UINT32_C(0) - (value & UINT32_C(1));
      value = (value >> 1U) ^ (UINT32_C(0xedb88320) & mask);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): index is bounded by the loop; at() would make this noexcept function throwing
    table[index] = value;
  }
  return table;
}

inline constexpr auto crc_table = make_crc_table();

inline auto crc32_bytes(const std::byte *data,
                        std::size_t size) noexcept -> std::uint32_t {
  /* IEEE CRC-32, reflected polynomial 0xEDB88320; CRC-32("") == 0. */
  std::uint32_t crc = UINT32_C(0xffffffff);
  for (const std::byte byte : std::span<const std::byte>(data, size)) {
    crc =
        (crc >> kBitsPerByte) ^
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): masked index is bounded; at() would make this noexcept function throwing
        crc_table[(crc ^ byte_value(byte)) & UINT32_C(0xff)];
  }
  return ~crc;
}

inline auto find_byte(const std::byte *data, std::size_t size,
                      std::byte value) noexcept -> std::size_t {
  if (size == 0) {
    return static_cast<std::size_t>(-1);
  }
  const std::span<const std::byte> bytes(data, size);
  const void *found = std::memchr(bytes.data(), byte_value(value), size);
  if (found == nullptr) {
    return static_cast<std::size_t>(-1);
  }
  return static_cast<std::size_t>(
      std::distance(bytes.data(), static_cast<const std::byte *>(found)));
}

inline auto starts_with_bytes(const std::byte *data, std::size_t size,
                              const std::byte *prefix,
                              std::size_t prefix_size) noexcept -> bool {
  if (prefix_size > size) {
    return false;
  }
  return prefix_size == 0 || std::memcmp(data, prefix, prefix_size) == 0;
}

inline auto contains_bytes(const std::byte *data, std::size_t size,
                           const std::byte *needle,
                           std::size_t needle_size) noexcept -> bool {
  if (needle_size == 0) {
    return true;
  }
  if (needle_size > size) {
    return false;
  }
  const std::span<const std::byte> haystack(data, size);
  const std::span<const std::byte> needle_view(needle, needle_size);
  return std::search(haystack.begin(), haystack.end(), needle_view.begin(),
                     needle_view.end()) != haystack.end();
}

inline auto compare_bytes(const std::byte *left, std::size_t left_size,
                          const std::byte *right,
                          std::size_t right_size) noexcept -> int {
  const std::size_t common = left_size < right_size ? left_size : right_size;
  if (common != 0) {
    const int order = std::memcmp(left, right, common);
    if (order != 0) {
      return order < 0 ? -1 : 1;
    }
  }
  if (left_size < right_size) {
    return -1;
  }
  if (left_size > right_size) {
    return 1;
  }
  return 0;
}

inline auto order_from_int(int value) noexcept -> std::strong_ordering {
  if (value < 0) {
    return std::strong_ordering::less;
  }
  if (value > 0) {
    return std::strong_ordering::greater;
  }
  return std::strong_ordering::equal;
}

inline auto map_receive_status(status code) noexcept -> drain_status {
  switch (code) {
  case status::removed:
    return drain_status::removed;
  case status::corrupt:
    return drain_status::corrupt;
  case status::forked:
    return drain_status::forked;
  case status::exhausted:
    return drain_status::exhausted;
  default:
    return drain_status::invalid;
  }
}

struct channel_extent {
  std::uint64_t slots;
  std::uint64_t slot_size;
};

// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding): cache-line atomics.
struct state {
  mpmc_shm *handle = nullptr;
  std::uint64_t capacity = 0;
  std::uint64_t slot_size = 0;
  nonce generation{};
  const volatile std::uint64_t *fork_epoch = nullptr;
  std::uint64_t epoch = 0;
  /* Written only on explicit pin/retain and on a failed recycle.  Keep these
   * atomics on their own lines away from the read-mostly fields. */
  alignas(kCacheLineBytes) std::atomic<std::uint64_t> pinned{0};
  alignas(kCacheLineBytes) std::atomic<std::uint64_t> recycle_failures{0};

  state(mpmc_shm *channel_handle, channel_extent extent, nonce gen,
        const volatile std::uint64_t *epoch_pointer,
        std::uint64_t created_epoch) noexcept
      : handle(channel_handle), capacity(extent.slots),
        slot_size(extent.slot_size), generation(gen), fork_epoch(epoch_pointer),
        epoch(created_epoch) {}

  ~state() {
    if (handle != nullptr) {
      mpmc_shm_close(handle);
    }
  }

  state(const state &) = delete;
  auto operator=(const state &) -> state & = delete;
  state(state &&) = delete;
  auto operator=(state &&) -> state & = delete;

  [[nodiscard]] auto forked() const noexcept -> bool {
    return fork_epoch == nullptr || *fork_epoch != epoch;
  }
};

struct plan;

} /* namespace detail */

class pinned_borrow;
class borrow_ref;

/*
 * An explicitly retained message.  Move-only; owns the C message token and a
 * strong reference to the fluent channel state.  The state outlives the channel
 * object while this handle exists, so the mapping cannot be closed underneath
 * it.
 *
 * release() is idempotent.  A released, moved-from, or forked handle is
 * invalid.  A failed release is not retried and may leak the slot for that
 * generation; it also increments the channel's recycle-failure counter.  The
 * destructor is noexcept, never aborts, and performs a best-effort release.
 */
class pinned_borrow final {
public:
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  pinned_borrow(const pinned_borrow &) = delete;
  auto operator=(const pinned_borrow &) -> pinned_borrow & = delete;

  pinned_borrow(pinned_borrow &&other) noexcept
      : state_(std::move(other.state_)), raw_(other.raw_), data_(other.data_),
        size_(other.size_) {
    other.raw_ = mpmc_shm_message{};
    other.data_ = nullptr;
    other.size_ = 0;
  }

  auto operator=(pinned_borrow &&other) noexcept -> pinned_borrow & {
    if (this != &other) {
      (void)release();
      state_ = std::move(other.state_);
      raw_ = other.raw_;
      data_ = other.data_;
      size_ = other.size_;
      other.raw_ = mpmc_shm_message{};
      other.data_ = nullptr;
      other.size_ = 0;
    }
    return *this;
  }

  ~pinned_borrow() noexcept { (void)release(); }

  /* Zero for a released or moved-from handle.  An inherited, forked handle
   * reports its length but valid() is false. */
  [[nodiscard]] auto size() const noexcept -> std::size_t {
    return readable() ? size_ : 0;
  }
  [[nodiscard]] auto empty() const noexcept -> bool { return size() == 0; }

  /* Bounds-checked scalar access; throws std::out_of_range on a bad index and
   * std::logic_error if the handle is invalid.  For tight scans use
   * for_each_byte, a built-in, or typed loads.  Deliberately not
   * [[nodiscard]]: bounds failure must stay usable for callers that only use
   * at() for validation without a warnings-as-errors break. */
  // NOLINTNEXTLINE(modernize-use-nodiscard): validation-only callers may ignore the byte
  auto at(std::size_t index) const -> std::byte {
    require_readable();
    if (index >= size_) {
      throw std::out_of_range(
          "mpmc::shm::fluent::pinned_borrow::at: index out of range");
    }
    return std::span<const std::byte>(data_, size_)[index];
  }

  auto operator[](std::size_t index) const -> std::byte { return at(index); }

  [[nodiscard]] auto hash() const -> std::uint64_t {
    require_readable();
    return detail::hash_bytes(data_, size_);
  }

  [[nodiscard]] auto
  compare(const borrow_ref &other) const -> std::strong_ordering;
  [[nodiscard]] auto
  compare(const pinned_borrow &other) const -> std::strong_ordering {
    require_readable();
    other.require_readable();
    return detail::order_from_int(
        detail::compare_bytes(data_, size_, other.data_, other.size_));
  }

  [[nodiscard]] auto find(std::byte value) const -> std::size_t {
    require_readable();
    return detail::find_byte(data_, size_, value);
  }

  [[nodiscard]] auto
  starts_with(std::span<const std::byte> prefix) const -> bool {
    require_readable();
    return detail::starts_with_bytes(data_, size_, prefix.data(),
                                     prefix.size());
  }

  [[nodiscard]] auto crc32() const -> std::uint32_t {
    require_readable();
    return detail::crc32_bytes(data_, size_);
  }

  /* Bounds-checked scalar load; throws std::out_of_range on a bad range and
   * std::logic_error if the handle is invalid.  Deliberately not
   * [[nodiscard]]: validation-only callers may ignore the loaded value
   * without a warnings-as-errors break. */
  // NOLINTNEXTLINE(modernize-use-nodiscard): validation-only callers may ignore the loaded value
  template <std::integral T> auto load(std::size_t offset) const -> T {
    static_assert(!std::is_same_v<T, bool>, "bool is not a valid load type");
    require_readable();
    if (offset > size_ || sizeof(T) > size_ - offset) {
      throw std::out_of_range(
          "mpmc::shm::fluent::pinned_borrow::load: range out of bounds");
    }
    T value{};
    std::memcpy(&value,
                std::span<const std::byte>(data_, size_).subspan(offset).data(),
                sizeof(T));
    return value;
  }

  template <std::integral T> auto load_le(std::size_t offset) const -> T {
    T value = load<T>(offset);
    if constexpr (std::endian::native == std::endian::big) {
      value = detail::byteswap_integral(value);
    }
    return value;
  }

  template <std::integral T> auto load_be(std::size_t offset) const -> T {
    T value = load<T>(offset);
    if constexpr (std::endian::native == std::endian::little) {
      value = detail::byteswap_integral(value);
    }
    return value;
  }

  [[nodiscard]] auto valid() const noexcept -> bool {
    return raw_.owner != nullptr && !state_->forked();
  }

  /* Idempotent.  Returns invalid for a released/moved-from handle, forked for
   * an inherited handle, and the native recycle status otherwise. */
  [[nodiscard]] auto release() noexcept -> status;

private:
  friend class borrow_ref;

  pinned_borrow(std::shared_ptr<detail::state> channel_state,
                const mpmc_shm_message &raw, const std::byte *data,
                std::size_t size) noexcept
      : state_(std::move(channel_state)), raw_(raw), data_(data), size_(size) {
    state_->pinned.fetch_add(1, std::memory_order_relaxed);
  }

  [[nodiscard]] auto readable() const noexcept -> bool {
    return raw_.owner != nullptr;
  }

  void require_readable() const {
    if (!readable()) {
      throw std::logic_error(
          "mpmc::shm::fluent::pinned_borrow: handle is not valid");
    }
  }

  void finish() noexcept {
    if (state_ != nullptr) {
      state_->pinned.fetch_sub(1, std::memory_order_relaxed);
      state_.reset();
    }
    data_ = nullptr;
    size_ = 0;
  }

  std::shared_ptr<detail::state> state_;
  mpmc_shm_message raw_{};
  const std::byte *data_ = nullptr;
  std::size_t size_ = 0;
};

/*
 * Non-owning view of one published message, valid only during the terminal
 * action.  It is non-copyable and non-movable.  All reads are scalar and
 * bounds-checked; no payload pointer, span, iterator, or reference escapes.
 * The object is confined to its callback thread: even const reads are not
 * safe to call concurrently on one borrow_ref.
 *
 * The destructor is private so a callback cannot end the object's lifetime.
 * The terminal is the only owner.  Storing a pointer or reference to this
 * object beyond the callback is an ordinary C++ lifetime violation; the API
 * does not return one, but the language cannot reject it.
 */
class borrow_ref final {
public:
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  borrow_ref(const borrow_ref &) = delete;
  auto operator=(const borrow_ref &) -> borrow_ref & = delete;
  borrow_ref(borrow_ref &&) = delete;
  auto operator=(borrow_ref &&) -> borrow_ref & = delete;

  /* Zero after a successful pin or if the terminal already disposed the
   * message. */
  auto size() const noexcept -> std::size_t { return size_; }
  auto empty() const noexcept -> bool { return size_ == 0; }

  /* Bounds-checked scalar access.  at/operator[] throw std::out_of_range on a
   * bad index and std::logic_error after pin() or disposition.  For tight
   * scans use for_each_byte, a built-in, or typed loads. */
  auto at(std::size_t index) const -> std::byte {
    require_live();
    if (index >= size_) {
      throw std::out_of_range(
          "mpmc::shm::fluent::borrow_ref::at: index out of range");
    }
    return std::span<const std::byte>(data_, size_)[index];
  }

  auto operator[](std::size_t index) const -> std::byte { return at(index); }

  /* FNV-1a 64-bit; the empty payload hashes to the offset basis. */
  auto hash() const -> std::uint64_t {
    require_live();
    return detail::hash_bytes(data_, size_);
  }

  /* Lexicographic byte order. */
  auto compare(const borrow_ref &other) const -> std::strong_ordering {
    require_live();
    other.require_live();
    return detail::order_from_int(
        detail::compare_bytes(data_, size_, other.data_, other.size_));
  }

  /* Index of the first match, or npos. */
  auto find(std::byte value) const -> std::size_t {
    require_live();
    return detail::find_byte(data_, size_, value);
  }

  auto starts_with(std::span<const std::byte> prefix) const -> bool {
    require_live();
    return detail::starts_with_bytes(data_, size_, prefix.data(),
                                     prefix.size());
  }

  /* IEEE CRC-32 (reflected polynomial 0xEDB88320); empty payload is 0. */
  auto crc32() const -> std::uint32_t {
    require_live();
    return detail::crc32_bytes(data_, size_);
  }

  template <std::integral T> auto load(std::size_t offset) const -> T {
    static_assert(!std::is_same_v<T, bool>, "bool is not a valid load type");
    require_live();
    if (offset > size_ || sizeof(T) > size_ - offset) {
      throw std::out_of_range(
          "mpmc::shm::fluent::borrow_ref::load: range out of bounds");
    }
    T value{};
    std::memcpy(&value,
                std::span<const std::byte>(data_, size_).subspan(offset).data(),
                sizeof(T));
    return value;
  }

  template <std::integral T> auto load_le(std::size_t offset) const -> T {
    T value = load<T>(offset);
    if constexpr (std::endian::native == std::endian::big) {
      value = detail::byteswap_integral(value);
    }
    return value;
  }

  template <std::integral T> auto load_be(std::size_t offset) const -> T {
    T value = load<T>(offset);
    if constexpr (std::endian::native == std::endian::little) {
      value = detail::byteswap_integral(value);
    }
    return value;
  }

  /* Visits each byte once, by value, with a single validity check.  A visitor
   * that takes std::byte& is rejected: no payload address is handed out.
   * pin() is refused for the dynamic extent of the visit, so a visitor cannot
   * dispose and recycle the slot under the loop.  A visitor parameter declared
   * as const std::byte& binds to a temporary; do not retain its address. */
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the visitor is intentionally invoked as an lvalue, matching the is_invocable_v<F &, std::byte> contract
  template <typename F> void for_each_byte(F &&visitor) const {
    static_assert(std::is_invocable_v<F &, std::byte>,
                  "for_each_byte visitor must accept std::byte by value");
    require_live();
    const bool previous = visiting_;
    visiting_ = true;
    const std::span<const std::byte> bytes(data_, size_);
    const std::size_t length = bytes.size();
    try {
      for (std::size_t i = 0; i < length; ++i) {
        std::invoke(visitor,
                    std::byte{std::to_integer<unsigned char>(bytes[i])});
      }
    } catch (...) {
      visiting_ = previous;
      throw;
    }
    visiting_ = previous;
  }

  /*
   * One-shot transfer.  On success the borrow becomes invalid and the slot is
   * owned by the returned pinned_borrow.  A second call returns nullopt.  A
   * forked or otherwise invalid borrow returns nullopt and fails closed.
   */
  [[nodiscard]] auto pin() && noexcept -> std::optional<pinned_borrow>;

private:
  friend struct detail::plan;
  friend class pinned_borrow;

  borrow_ref(detail::state &channel_state,
             const std::shared_ptr<detail::state> &state_owner,
             mpmc_shm_message *raw, const std::byte *data,
             std::size_t size) noexcept
      : state_(&channel_state), owner_(&state_owner), raw_(raw), data_(data),
        size_(size) {}

  ~borrow_ref(); // NOLINT(performance-trivially-destructible): blocks std::bit_cast

  auto live() const noexcept -> bool { return valid_; }

  void require_live() const {
    if (!live()) {
      throw std::logic_error(
          "mpmc::shm::fluent::borrow_ref: message was pinned, forked, or is "
          "not live");
    }
  }

  /* True once pin() transferred the token out of the terminal's local token. */
  auto transferred() const noexcept -> bool { return raw_ == nullptr; }

  detail::state *state_ = nullptr;
  const std::shared_ptr<detail::state> *owner_ = nullptr;
  mpmc_shm_message *raw_ = nullptr;
  const std::byte *data_ = nullptr;
  std::size_t size_ = 0;
  bool valid_ = true;
  mutable bool visiting_ = false;
};

// NOLINTNEXTLINE(readability-redundant-inline-specifier): ODR, not in-class.
inline borrow_ref::~borrow_ref() = default;

/*
 * Callback-scoped read-only view used by the disposition terminals.  It is a
 * distinct façade, not a borrow_ref: it is non-copyable and non-movable, has a
 * private destructor, and is only constructed by the terminal around one live
 * message.  It deliberately has no token, state owner, pin(), conversion to
 * borrow_ref or pinned_borrow, and no data/span/iterator/pointer/reference-
 * returning access.  The object representation necessarily contains the
 * read-only payload address and length; a deliberate reinterpret_cast can
 * recover that address, but there is no live token to transfer or recycle.
 * That object-representation access and any escaped facade reference are
 * outside the supported contract, as with borrow_ref.
 */
class disposition_borrow final {
public:
  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  disposition_borrow(const disposition_borrow &) = delete;
  auto operator=(const disposition_borrow &) -> disposition_borrow & = delete;
  disposition_borrow(disposition_borrow &&) = delete;
  auto operator=(disposition_borrow &&) -> disposition_borrow & = delete;

  [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }
  [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }

  /* Deliberately not [[nodiscard]]: bounds failure must stay usable for
   * callers that only use at() for validation. */
  // NOLINTNEXTLINE(modernize-use-nodiscard): validation-only callers may ignore the byte
  auto at(std::size_t index) const -> std::byte {
    if (index >= size_) {
      throw std::out_of_range(
          "mpmc::shm::fluent::disposition_borrow::at: index out of range");
    }
    return std::span<const std::byte>(data_, size_)[index];
  }

  auto operator[](std::size_t index) const -> std::byte { return at(index); }

  [[nodiscard]] auto hash() const -> std::uint64_t {
    return detail::hash_bytes(data_, size_);
  }

  [[nodiscard]] auto
  compare(const disposition_borrow &other) const -> std::strong_ordering {
    return detail::order_from_int(
        detail::compare_bytes(data_, size_, other.data_, other.size_));
  }

  [[nodiscard]] auto find(std::byte value) const -> std::size_t {
    return detail::find_byte(data_, size_, value);
  }

  [[nodiscard]] auto
  starts_with(std::span<const std::byte> prefix) const -> bool {
    return detail::starts_with_bytes(data_, size_, prefix.data(),
                                     prefix.size());
  }

  [[nodiscard]] auto crc32() const -> std::uint32_t {
    return detail::crc32_bytes(data_, size_);
  }

  template <std::integral T>
  [[nodiscard]] auto load(std::size_t offset) const -> T {
    static_assert(!std::is_same_v<T, bool>, "bool is not a valid load type");
    if (offset > size_ || sizeof(T) > size_ - offset) {
      throw std::out_of_range(
          "mpmc::shm::fluent::disposition_borrow::load: range out of bounds");
    }
    T value{};
    std::memcpy(&value,
                std::span<const std::byte>(data_, size_).subspan(offset).data(),
                sizeof(T));
    return value;
  }

  template <std::integral T> auto load_le(std::size_t offset) const -> T {
    T value = load<T>(offset);
    if constexpr (std::endian::native == std::endian::big) {
      value = detail::byteswap_integral(value);
    }
    return value;
  }

  template <std::integral T> auto load_be(std::size_t offset) const -> T {
    T value = load<T>(offset);
    if constexpr (std::endian::native == std::endian::little) {
      value = detail::byteswap_integral(value);
    }
    return value;
  }

  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the visitor is intentionally invoked as an lvalue, matching the is_invocable_v<F &, std::byte> contract
  template <typename F> void for_each_byte(F &&visitor) const {
    static_assert(std::is_invocable_v<F &, std::byte>,
                  "for_each_byte visitor must accept std::byte by value");
    const std::span<const std::byte> bytes(data_, size_);
    for (std::size_t i = 0; i < size_; ++i) {
      std::invoke(visitor, std::byte{std::to_integer<unsigned char>(bytes[i])});
    }
  }

private:
  friend struct detail::plan;

  disposition_borrow(const std::byte *data, std::size_t size) noexcept
      : data_(data), size_(size) {}

  /* The user-provided destructor keeps the façade non-trivially copyable so
   * std::bit_cast stays rejected; the terminal is its only owner. */
  ~disposition_borrow() noexcept {
    static_assert(!std::is_trivially_copyable_v<disposition_borrow>,
                  "the disposition façade must stay non-trivially copyable");
  }

  const std::byte *data_ = nullptr;
  std::size_t size_ = 0;
};

inline auto
pinned_borrow::compare(const borrow_ref &other) const -> std::strong_ordering {
  require_readable();
  other.require_live();
  return detail::order_from_int(
      detail::compare_bytes(data_, size_, other.data_, other.size_));
}

inline auto borrow_ref::pin() && noexcept -> std::optional<pinned_borrow> {
  if (!live() || visiting_ || state_->forked()) {
    return std::nullopt;
  }
  valid_ = false;
  pinned_borrow result(*owner_, *raw_, data_, size_);
  *raw_ = mpmc_shm_message{};
  raw_ = nullptr;
  data_ = nullptr;
  size_ = 0;
  return result;
}

inline auto pinned_borrow::release() noexcept -> status {
  if (raw_.owner == nullptr) {
    finish();
    return status::invalid;
  }
  if (state_->forked()) {
    /* Do not call release across the fork.  Abandon the token for this
     * generation instead of recycling it into the child's free queue. */
    raw_ = mpmc_shm_message{};
    data_ = nullptr;
    size_ = 0;
    state_->recycle_failures.fetch_add(1, std::memory_order_relaxed);
    finish();
    return status::forked;
  }

  mpmc_shm_message raw = raw_;
  raw_ = mpmc_shm_message{};
  const status result =
      mpmc::shm::to_status(mpmc_shm_release(state_->handle, &raw));
  if (result != status::ok) {
    state_->recycle_failures.fetch_add(1, std::memory_order_relaxed);
  }
  finish();
  return result;
}

namespace detail {

/* Scale a positive duration to non-negative clock ticks, saturating at
 * limit.  Integral durations use exact rational arithmetic when a 128-bit
 * intermediate is available; floating durations fall back to long double.
 * The caller has already rejected non-positive and NaN counts; this only
 * scales and saturates, so it reports no status of its own. */
template <typename Rep, typename Period>
auto scaled_to_clock_ticks(
    std::chrono::duration<Rep, Period> value,
    std::make_unsigned_t<std::chrono::steady_clock::duration::rep> limit,
    std::make_unsigned_t<std::chrono::steady_clock::duration::rep>
        &ticks) noexcept -> void {
  using clock_duration = std::chrono::steady_clock::duration;
  using unsigned_rep = std::make_unsigned_t<typename clock_duration::rep>;
  const long double converted =
      static_cast<long double>(value.count()) *
      static_cast<long double>(Period::num) *
      static_cast<long double>(clock_duration::period::den) /
      (static_cast<long double>(Period::den) *
       static_cast<long double>(clock_duration::period::num));
  if (!std::isfinite(converted) ||
      converted >= static_cast<long double>(limit)) {
    ticks = limit;
    return;
  }
  const long double rounded = std::ceil(converted);
  ticks = rounded >= static_cast<long double>(limit)
              ? limit
              : static_cast<unsigned_rep>(rounded);
}

template <typename Rep, typename Period>
auto duration_to_clock_ticks(
    std::chrono::duration<Rep, Period> value,
    std::make_unsigned_t<std::chrono::steady_clock::duration::rep> limit,
    std::make_unsigned_t<std::chrono::steady_clock::duration::rep>
        &ticks) noexcept -> bool {
  if (!(value.count() > Rep{0})) {
    return false;
  }
  /* libstdc++ in strict C++20 does not classify the GNU 128-bit extensions as
   * integral.  Recognize them explicitly so the exact path is used. */
#if defined(__SIZEOF_INT128__)
  using clock_duration = std::chrono::steady_clock::duration;
  using unsigned_rep = std::make_unsigned_t<typename clock_duration::rep>;
  __extension__ typedef __int128 wide_signed;
  __extension__ typedef unsigned __int128 wide_unsigned;
  if constexpr (std::is_integral_v<Rep> ||
                std::is_same_v<std::remove_cv_t<Rep>, wide_signed> ||
                std::is_same_v<std::remove_cv_t<Rep>, wide_unsigned>) {
    __extension__ typedef unsigned __int128 u128;
    const u128 numerator = static_cast<u128>(Period::num) *
                           static_cast<u128>(clock_duration::period::den);
    const u128 denominator = static_cast<u128>(Period::den) *
                             static_cast<u128>(clock_duration::period::num);
    const u128 count = static_cast<u128>(value.count());
    const u128 limit_wide = static_cast<u128>(limit);
    u128 product = 0;
    if (__builtin_mul_overflow(count, numerator, &product)) {
      ticks = limit;
      return true;
    }
    const u128 quotient = product / denominator;
    const u128 rounded = quotient + (product % denominator == 0 ? 0 : 1);
    ticks = rounded >= limit_wide ? limit : static_cast<unsigned_rep>(rounded);
    return true;
  } else {
    scaled_to_clock_ticks(value, limit, ticks);
    return true;
  }
#else
  scaled_to_clock_ticks(value, limit, ticks);
  return true;
#endif
}

/* Absolute clock count for a relative wait, or false when the wait is
 * already expired.  Ticks are compared with the actual headroom to the clock
 * maximum, so a negative epoch count does not clamp the delta early. */
template <typename Rep, typename Period>
auto relative_deadline(
    std::chrono::steady_clock::duration::rep now_count,
    std::chrono::steady_clock::duration::rep max_count,
    std::chrono::duration<Rep, Period> wait,
    std::chrono::steady_clock::duration::rep &result) noexcept -> bool {
  using rep = std::chrono::steady_clock::duration::rep;
  using unsigned_rep = std::make_unsigned_t<rep>;
  if (!(wait.count() > Rep{0})) {
    return false;
  }
  if (now_count >= max_count) {
    result = max_count;
    return true;
  }
  const unsigned_rep headroom = static_cast<unsigned_rep>(max_count) -
                                static_cast<unsigned_rep>(now_count);
  unsigned_rep ticks = 0;
  (void)duration_to_clock_ticks(wait, headroom, ticks);
  if (ticks >= headroom) {
    result = max_count;
    return true;
  }
  const unsigned_rep absolute = static_cast<unsigned_rep>(now_count) + ticks;
  result = static_cast<rep>(absolute);
  return true;
}

/* Immutable execution plan copied or moved out of a recipe before any user
 * code runs.  A callback can destroy or reassign the recipe; this plan and its
 * state owner stay valid for the whole terminal. */
struct plan {
  std::shared_ptr<state> channel_state;
  std::optional<std::byte> first_byte;
  bool first_byte_conflict = false;
  std::optional<std::uint64_t> min_length;
  std::optional<std::uint64_t> max_length;
  std::vector<std::byte> prefix;
  bool prefix_conflict = false;
  std::vector<std::vector<std::byte>> needles;
  std::optional<std::uint64_t> take;
  std::optional<std::uint64_t> attempt_budget;
  std::optional<std::chrono::steady_clock::time_point> deadline;
  stop_token stop;
  std::function<bool()> stop_when;

  explicit plan(std::shared_ptr<state> channel) noexcept
      : channel_state(std::move(channel)) {}

  plan(const plan &) = default;
  plan(plan &&) noexcept = default;
  auto operator=(const plan &) -> plan & = default;
  auto operator=(plan &&) noexcept -> plan & = default;
  ~plan() = default;

  [[nodiscard]] auto valid_config() const noexcept -> bool {
    if (!channel_state || first_byte_conflict || prefix_conflict) {
      return false;
    }
    const std::uint64_t slot_size = channel_state->slot_size;
    if (first_byte.has_value() && max_length.has_value() && *max_length == 0) {
      return false;
    }
    if (min_length.has_value() && max_length.has_value() &&
        *min_length > *max_length) {
      return false;
    }
    if (min_length.has_value() && *min_length > slot_size) {
      return false;
    }
    if (prefix.size() > slot_size) {
      return false;
    }
    if (first_byte.has_value() && !prefix.empty() &&
        prefix.front() != *first_byte) {
      return false;
    }
    if (max_length.has_value() && prefix.size() > *max_length) {
      return false;
    }
    const bool all_fit =
        std::ranges::all_of(needles, [&](const std::vector<std::byte> &needle) {
          return needle.size() <= slot_size &&
                 (!max_length.has_value() || needle.size() <= *max_length);
        });
    return all_fit;
  }

  auto passes_filters(const std::byte *data,
                      std::size_t size) const noexcept -> bool {
    if (first_byte.has_value() && (size == 0 || *data != *first_byte)) {
      return false;
    }
    const auto length = static_cast<std::uint64_t>(size);
    if (min_length.has_value() && length < *min_length) {
      return false;
    }
    if (max_length.has_value() && length > *max_length) {
      return false;
    }
    if (!prefix.empty() &&
        !starts_with_bytes(data, size, prefix.data(), prefix.size())) {
      return false;
    }
    return std::ranges::all_of(
        needles, [&](const std::vector<std::byte> &needle) {
          return contains_bytes(data, size, needle.data(), needle.size());
        });
  }

  [[nodiscard]] auto stop_requested() const -> bool {
    if (stop.stop_possible() && stop.stop_requested()) {
      return true;
    }
    return stop_when && stop_when();
  }

  /* Deadlines are polled only at attempt boundaries.  They never preempt an
   * in-flight callback or native disposition. */
  [[nodiscard]] auto deadline_reached() const noexcept -> bool {
    return deadline.has_value() &&
           std::chrono::steady_clock::now() >= *deadline;
  }

  using clock_duration = std::chrono::steady_clock::duration;
  using clock_time = std::chrono::steady_clock::time_point;

  /* Pure deadline cap: scale `pause` by the headroom between now_count and
   * deadline_count, clamped to the clock rep maximum.  Split out so the
   * arithmetic is unit-testable without a live steady clock. */
  template <typename Duration>
  [[nodiscard]] static auto
  cap_pause(clock_duration::rep now_count, clock_duration::rep deadline_count,
            Duration pause) noexcept -> clock_duration {
    using rep = typename clock_duration::rep;
    using unsigned_rep = std::make_unsigned_t<rep>;
    if (deadline_count <= now_count) {
      return clock_duration::zero();
    }
    const unsigned_rep remaining = static_cast<unsigned_rep>(deadline_count) -
                                   static_cast<unsigned_rep>(now_count);
    unsigned_rep requested = 0;
    if (!duration_to_clock_ticks(pause, remaining, requested)) {
      return clock_duration::zero();
    }
    const auto max_rep =
        static_cast<unsigned_rep>(std::numeric_limits<rep>::max());
    const unsigned_rep chosen = requested < max_rep ? requested : max_rep;
    return clock_duration(static_cast<rep>(chosen));
  }

  template <typename Duration>
  [[nodiscard]] auto
  cap_to_deadline(Duration pause) const noexcept -> clock_duration {
    if (!deadline.has_value()) {
      return std::chrono::duration_cast<clock_duration>(pause);
    }
    const clock_time now = std::chrono::steady_clock::now();
    return cap_pause(now.time_since_epoch().count(),
                     deadline->time_since_epoch().count(), pause);
  }

  auto release_message(mpmc_shm_message &raw,
                       drain_result &result) const noexcept -> bool {
    if (raw.owner == nullptr) {
      return true;
    }
    if (!channel_state || channel_state->handle == nullptr) {
      raw = mpmc_shm_message{};
      ++result.cleanup_failures;
      result.release_status = status::invalid;
      if (channel_state) {
        channel_state->recycle_failures.fetch_add(1, std::memory_order_relaxed);
      }
      return false;
    }
    const status code =
        mpmc::shm::to_status(mpmc_shm_release(channel_state->handle, &raw));
    if (code == status::ok) {
      ++result.releases;
      return true;
    }
    /* The token is consumed or abandoned either way; never retry. */
    raw = mpmc_shm_message{};
    ++result.cleanup_failures;
    result.release_status = code;
    channel_state->recycle_failures.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  /*
   * Exactly one native requeue attempt.  Success counts a requeue and leaves
   * no token.  Failure abandons the token (the C call either consumed it or
   * rejected it without doing so); it is counted, never retried as a release.
   */
  auto requeue_message(mpmc_shm_message &raw,
                       drain_result &result) const noexcept -> bool {
    if (raw.owner == nullptr) {
      result.requeue_status = status::invalid;
      return false;
    }
    if (!channel_state || channel_state->handle == nullptr) {
      raw = mpmc_shm_message{};
      ++result.cleanup_failures;
      result.requeue_status = status::invalid;
      if (channel_state) {
        channel_state->recycle_failures.fetch_add(1, std::memory_order_relaxed);
      }
      return false;
    }
    const status code =
        mpmc::shm::to_status(mpmc_shm_requeue(channel_state->handle, &raw));
    if (code == status::ok) {
      ++result.requeues;
      result.requeue_status = status::ok;
      return true;
    }
    raw = mpmc_shm_message{};
    ++result.cleanup_failures;
    result.requeue_status = code;
    channel_state->recycle_failures.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  static constexpr auto initial_backoff = std::chrono::microseconds{50};
  static constexpr auto max_backoff = std::chrono::microseconds{200};

  [[nodiscard]] auto preflight() const -> std::optional<drain_result> {
    drain_result result;
    if (!channel_state) {
      result.status = drain_status::invalid;
      result.receive_status = status::invalid;
      return result;
    }
    if (channel_state->forked()) {
      result.status = drain_status::forked;
      result.receive_status = status::forked;
      return result;
    }
    if (!valid_config()) {
      result.status = drain_status::invalid;
      result.receive_status = status::invalid;
      return result;
    }
    if (take.has_value() && *take == 0) {
      result.status = drain_status::completed;
      result.take_satisfied = true;
      return result;
    }
    return std::nullopt;
  }

  [[nodiscard]] auto
  loop_limit(const drain_result &result, bool unlimited_budget,
             std::uint64_t budget) const -> std::optional<drain_status> {
    if (take.has_value() && result.matches >= *take) {
      return drain_status::completed;
    }
    if (stop_requested()) {
      return drain_status::stopped;
    }
    if (deadline_reached()) {
      return drain_status::timed_out;
    }
    if (!unlimited_budget && result.attempts >= budget) {
      return drain_status::attempt_budget;
    }
    return std::nullopt;
  }

  [[nodiscard]] auto
  wait_for_message(bool blocking, bool unlimited_budget, std::uint64_t budget,
                   const drain_result &result,
                   std::chrono::microseconds &backoff,
                   unsigned &spins) const -> std::optional<drain_status> {
    if (!blocking) {
      /* A non-blocking attempt that was legal at the boundary returns its
       * observation even if the deadline elapses during the native call. */
      return drain_status::empty;
    }
    if (stop_requested()) {
      return drain_status::stopped;
    }
    if (deadline_reached()) {
      return drain_status::timed_out;
    }
    if (!unlimited_budget && result.attempts >= budget) {
      return drain_status::attempt_budget;
    }
    if (spins < kYieldSpins) {
      ++spins;
      std::this_thread::yield();
      return std::nullopt;
    }
    const clock_duration pause = cap_to_deadline(backoff);
    if (deadline.has_value() && pause == clock_duration::zero()) {
      return drain_status::timed_out;
    }
    std::this_thread::sleep_for(pause);
    if (backoff < max_backoff) {
      backoff *= 2;
      if (backoff > max_backoff) {
        backoff = max_backoff;
      }
    }
    return std::nullopt;
  }

  auto abandon_forked(mpmc_shm_message &raw,
                      drain_result &result) const -> drain_status {
    raw = mpmc_shm_message{};
    ++result.cleanup_failures;
    channel_state->recycle_failures.fetch_add(1, std::memory_order_relaxed);
    result.release_status = status::forked;
    result.receive_status = status::forked;
    return drain_status::forked;
  }

  auto reject_corrupt(mpmc_shm_message &raw, drain_result &result,
                      mpmc_shm *handle, std::uint64_t capacity,
                      std::uint64_t slot_size) const -> bool {
    if (raw.owner == handle && raw.data != nullptr && raw.slot < capacity &&
        raw.len <= slot_size) {
      return false;
    }
    result.receive_status = status::corrupt;
    if (raw.owner == handle && raw.slot < capacity) {
      (void)release_message(raw, result);
      result.receive_status = status::corrupt;
    } else {
      /* No safe slot identity: abandon and account for it. */
      raw = mpmc_shm_message{};
      ++result.cleanup_failures;
      channel_state->recycle_failures.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
  }

  template <typename Action>
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally invoked as an lvalue, matching the is_invocable_v<Action &, borrow_ref &> contract
  auto handle_message(Action &&action, mpmc_shm_message &raw,
                      drain_result &result, status received, mpmc_shm *handle,
                      std::uint64_t capacity, std::uint64_t slot_size,
                      std::chrono::microseconds &backoff,
                      unsigned &spins) -> std::optional<drain_status> {
    if (received != status::ok) {
      result.receive_status = received;
      return map_receive_status(received);
    }

    result.receive_status = status::ok;
    ++result.receives;

    if (channel_state->forked()) {
      return abandon_forked(raw, result);
    }

    /* Validate the published descriptor before forming a view.  The C ABI
     * guarantees these invariants on success; these checks make a corrupt
     * peer or a broken C invariant fail closed. */
    if (reject_corrupt(raw, result, handle, capacity, slot_size)) {
      return drain_status::corrupt;
    }

    const auto size = static_cast<std::size_t>(raw.len);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): byte view of the C ABI buffer; std::byte has the same object representation
    const auto *data = reinterpret_cast<const std::byte *>(raw.data);

    if (!passes_filters(data, size)) {
      if (!release_message(raw, result)) {
        return drain_status::cleanup_failure;
      }
      spins = 0;
      backoff = initial_backoff;
      return std::nullopt;
    }

    ++result.matches;
    borrow_ref borrow(*channel_state, channel_state, &raw, data, size);
    flow action_flow = flow::next;
    try {
      action_flow = std::invoke(action, borrow);
    } catch (...) {
      if (!borrow.transferred()) {
        /* The callback failed; release best-effort and propagate.  A
         * cleanup failure is counted on the state and is not lost. */
        (void)release_message(raw, result);
      }
      throw;
    }

    if (channel_state->forked()) {
      if (borrow.transferred()) {
        ++result.transfers;
      } else {
        raw = mpmc_shm_message{};
        ++result.cleanup_failures;
        channel_state->recycle_failures.fetch_add(1, std::memory_order_relaxed);
        result.release_status = status::forked;
      }
      result.receive_status = status::forked;
      return drain_status::forked;
    }

    if (borrow.transferred()) {
      ++result.transfers;
    } else if (!release_message(raw, result)) {
      return drain_status::cleanup_failure;
    }

    if (action_flow == flow::stop) {
      return drain_status::stopped;
    }
    spins = 0;
    backoff = initial_backoff;
    return std::nullopt;
  }

  template <typename Action>
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally invoked as an lvalue, matching the is_invocable_v<Action &, disposition_borrow &> contract
  auto handle_disposition(Action &&action, mpmc_shm_message &raw,
                          drain_result &result, status received,
                          mpmc_shm *handle, std::uint64_t capacity,
                          std::uint64_t slot_size,
                          std::chrono::microseconds &backoff,
                          unsigned &spins) -> std::optional<drain_status> {
    if (received != status::ok) {
      result.receive_status = received;
      return map_receive_status(received);
    }

    result.receive_status = status::ok;
    ++result.receives;

    if (channel_state->forked()) {
      return abandon_forked(raw, result);
    }

    if (reject_corrupt(raw, result, handle, capacity, slot_size)) {
      return drain_status::corrupt;
    }

    const auto size = static_cast<std::size_t>(raw.len);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): byte view of the C ABI buffer; std::byte has the same object representation
    const auto *data = reinterpret_cast<const std::byte *>(raw.data);

    if (!passes_filters(data, size)) {
      if (!release_message(raw, result)) {
        return drain_status::cleanup_failure;
      }
      spins = 0;
      backoff = initial_backoff;
      return std::nullopt;
    }

    ++result.matches;
    disposition chosen = disposition::ack;
    try {
      {
        /* The façade's lifetime ends here, before the native disposition.
         * It deliberately has no token, state owner, or pinnable borrow. */
        disposition_borrow facade(data, size);
        chosen = std::invoke(action, facade);
      }
    } catch (...) {
      /* The callback failed; release best-effort and propagate.  There is
       * no implicit requeue on the exception path. */
      (void)release_message(raw, result);
      throw;
    }

    if (chosen != disposition::ack && chosen != disposition::ack_and_stop &&
        chosen != disposition::requeue) {
      /* A forged enum value is not a disposition.  Release the token once
       * and let the contract violation propagate; never guess `ack`. */
      (void)release_message(raw, result);
      throw std::invalid_argument(
          "mpmc::shm::fluent: action returned an invalid disposition");
    }

    if (chosen == disposition::requeue) {
      /* Requeue is a successful terminal only when the C call accepts the
       * token.  No fork pre-check here: a FORKED result is recorded as a
       * failed requeue (cleanup_failure with requeue_status), never retried
       * as a release. */
      (void)requeue_message(raw, result);
      if (result.requeue_status != status::ok) {
        return drain_status::cleanup_failure;
      }
      return drain_status::requeued;
    }

    if (channel_state->forked()) {
      return abandon_forked(raw, result);
    }

    if (!release_message(raw, result)) {
      return drain_status::cleanup_failure;
    }

    if (chosen == disposition::ack_and_stop) {
      return drain_status::stopped;
    }
    spins = 0;
    backoff = initial_backoff;
    return std::nullopt;
  }

  template <typename Action>
  [[nodiscard]] auto run(Action &&action, bool blocking) -> drain_result {
    if (auto early = preflight(); early.has_value()) {
      return *early;
    }
    drain_result result;

    mpmc_shm *const handle = channel_state->handle;
    const std::uint64_t capacity = channel_state->capacity;
    const std::uint64_t slot_size = channel_state->slot_size;

    auto finish = [&](drain_status code) -> drain_result {
      result.status = code;
      result.take_satisfied = take.has_value() && result.matches >= *take;
      return result;
    };

    const bool unlimited_budget = !attempt_budget.has_value() && blocking;
    const std::uint64_t budget =
        attempt_budget.has_value() ? *attempt_budget : capacity + 1;
    std::chrono::microseconds backoff = initial_backoff;
    unsigned spins = 0;

    for (;;) {
      if (auto limit = loop_limit(result, unlimited_budget, budget);
          limit.has_value()) {
        return finish(*limit);
      }

      mpmc_shm_message raw{};
      ++result.attempts;
      const status received =
          mpmc::shm::to_status(mpmc_shm_try_recv(handle, &raw));

      if (received == status::empty) {
        result.receive_status = received;
        if (auto wait = wait_for_message(blocking, unlimited_budget, budget,
                                         result, backoff, spins);
            wait.has_value()) {
          return finish(*wait);
        }
        continue;
      }

      if (auto step = handle_message(std::forward<Action>(action), raw, result,
                                     received, handle, capacity, slot_size,
                                     backoff, spins);
          step.has_value()) {
        return finish(*step);
      }
    }
  }

  /*
   * Disposition terminal.  The action sees a disposition_borrow whose scope
   * ends before the wrapper performs exactly one native disposition.  A
   * callback exception releases the token once and propagates; it never
   * requeues implicitly.
   */
  template <typename Action>
  [[nodiscard]] auto run_disposition(Action &&action,
                                     bool blocking) -> drain_result {
    if (auto early = preflight(); early.has_value()) {
      return *early;
    }
    drain_result result;

    mpmc_shm *const handle = channel_state->handle;
    const std::uint64_t capacity = channel_state->capacity;
    const std::uint64_t slot_size = channel_state->slot_size;

    auto finish = [&](drain_status code) -> drain_result {
      result.status = code;
      result.take_satisfied = take.has_value() && result.matches >= *take;
      return result;
    };

    const bool unlimited_budget = !attempt_budget.has_value() && blocking;
    const std::uint64_t budget =
        attempt_budget.has_value() ? *attempt_budget : capacity + 1;
    std::chrono::microseconds backoff = initial_backoff;
    unsigned spins = 0;

    for (;;) {
      if (auto limit = loop_limit(result, unlimited_budget, budget);
          limit.has_value()) {
        return finish(*limit);
      }

      mpmc_shm_message raw{};
      ++result.attempts;
      const status received =
          mpmc::shm::to_status(mpmc_shm_try_recv(handle, &raw));

      if (received == status::empty) {
        result.receive_status = received;
        if (auto wait = wait_for_message(blocking, unlimited_budget, budget,
                                         result, backoff, spins);
            wait.has_value()) {
          return finish(*wait);
        }
        continue;
      }

      if (auto step = handle_disposition(std::forward<Action>(action), raw,
                                         result, received, handle, capacity,
                                         slot_size, backoff, spins);
          step.has_value()) {
        return finish(*step);
      }
    }
  }
};

} /* namespace detail */

/*
 * Lazy consumer recipe.  Copying a recipe copies an immutable plan; it does
 * not copy a cursor or fork a stream.  A terminal copies or moves the plan into
 * a local before invoking the action.  A stored std::function stop predicate is
 * copied during that snapshot, so its copy/move/destructor must not reenter the
 * recipe or channel.  The builders are not synchronized against concurrent use
 * of the same recipe object.
 */
class [[nodiscard]] recipe {
public:
  ~recipe() = default;
  recipe(recipe &&) noexcept = default;
  recipe(const recipe &) = default;
  auto operator=(recipe &&) noexcept -> recipe & = default;
  auto operator=(const recipe &) -> recipe & = default;

  [[nodiscard]] auto keep_if_first_byte(std::byte value) const -> recipe {
    recipe next(*this);
    if (next.plan_.first_byte.has_value() && *next.plan_.first_byte != value) {
      next.plan_.first_byte_conflict = true;
    } else {
      next.plan_.first_byte = value;
    }
    return next;
  }

  template <std::integral T>
  [[nodiscard]] auto keep_if_length_at_least(T minimum) const -> recipe {
    static_assert(!std::is_same_v<T, bool>, "bool is not a valid length");
    if constexpr (std::is_signed_v<T>) {
      if (minimum < 0) {
        throw std::invalid_argument(
            "mpmc::shm::fluent::recipe::keep_if_length_at_least: negative "
            "minimum");
      }
    }
    return keep_if_length_at_least_u64(static_cast<std::uint64_t>(minimum));
  }

  /* Inclusive lower and upper bounds. */
  template <std::integral T, std::integral U>
  [[nodiscard]] auto keep_if_length_range(T minimum,
                                          U maximum) const -> recipe {
    static_assert(!std::is_same_v<T, bool> && !std::is_same_v<U, bool>,
                  "bool is not a valid length");
    if constexpr (std::is_signed_v<T>) {
      if (minimum < 0) {
        throw std::invalid_argument(
            "mpmc::shm::fluent::recipe::keep_if_length_range: negative "
            "minimum");
      }
    }
    if constexpr (std::is_signed_v<U>) {
      if (maximum < 0) {
        throw std::invalid_argument(
            "mpmc::shm::fluent::recipe::keep_if_length_range: negative "
            "maximum");
      }
    }
    const auto low = static_cast<std::uint64_t>(minimum);
    const auto high = static_cast<std::uint64_t>(maximum);
    if (low > high) {
      throw std::invalid_argument(
          "mpmc::shm::fluent::recipe::keep_if_length_range: minimum exceeds "
          "maximum");
    }
    recipe next(*this);
    next.plan_.min_length = next.plan_.min_length.has_value()
                                ? std::max(*next.plan_.min_length, low)
                                : low;
    next.plan_.max_length = next.plan_.max_length.has_value()
                                ? std::min(*next.plan_.max_length, high)
                                : high;
    return next;
  }

  [[nodiscard]] auto
  keep_if_prefix(std::span<const std::byte> prefix) const -> recipe {
    if (prefix.empty()) {
      return *this;
    }
    recipe next(*this);
    if (next.plan_.prefix.empty()) {
      next.plan_.prefix.assign(prefix.begin(), prefix.end());
      return next;
    }
    const bool new_extends_old = detail::starts_with_bytes(
        prefix.data(), prefix.size(), next.plan_.prefix.data(),
        next.plan_.prefix.size());
    const bool old_extends_new = detail::starts_with_bytes(
        next.plan_.prefix.data(), next.plan_.prefix.size(), prefix.data(),
        prefix.size());
    if (new_extends_old) {
      next.plan_.prefix.assign(prefix.begin(), prefix.end());
    } else if (!old_extends_new) {
      next.plan_.prefix_conflict = true;
    }
    return next;
  }

  [[nodiscard]] auto
  keep_if_contains(std::span<const std::byte> needle) const -> recipe {
    if (needle.empty()) {
      return *this;
    }
    recipe next(*this);
    next.plan_.needles.emplace_back(needle.begin(), needle.end());
    return next;
  }

  /* Counts matches after the keep_if_* conditions; take(0) receives nothing. */
  template <std::integral T>
  [[nodiscard]] auto take(T matches) const -> recipe {
    static_assert(!std::is_same_v<T, bool>, "bool is not a valid count");
    if constexpr (std::is_signed_v<T>) {
      if (matches < 0) {
        throw std::invalid_argument(
            "mpmc::shm::fluent::recipe::take: negative count");
      }
    }
    recipe next(*this);
    next.plan_.take = static_cast<std::uint64_t>(matches);
    return next;
  }

  /* Bounds receive calls, including rejected and empty scans. */
  template <std::integral T>
  [[nodiscard]] auto attempt_budget(T attempts) const -> recipe {
    static_assert(!std::is_same_v<T, bool>, "bool is not a valid count");
    if constexpr (std::is_signed_v<T>) {
      if (attempts < 0) {
        throw std::invalid_argument(
            "mpmc::shm::fluent::recipe::attempt_budget: negative count");
      }
    }
    recipe next(*this);
    next.plan_.attempt_budget = static_cast<std::uint64_t>(attempts);
    return next;
  }

  /*
   * Absolute deadline for every terminal.  It is checked only at attempt
   * boundaries (take, stop, deadline, budget), never inside a callback or
   * native disposition.  A non-blocking Empty returns empty unless the
   * deadline has already been reached; a blocking wait caps its sleep.
   */
  [[nodiscard]] auto
  deadline(std::chrono::steady_clock::time_point when) const -> recipe {
    recipe next(*this);
    next.plan_.deadline = when;
    return next;
  }

  /* Relative form, evaluated when the recipe is built.  timeout(0) reaches
   * the first boundary already expired, so it times out before receiving
   * unless take(0) satisfies the terminal first.  NaN and non-positive waits
   * are treated as already expired; an infinite or oversized wait saturates
   * at the clock's maximum time point.  Integral durations are converted with
   * exact integer arithmetic (when a 128-bit intermediate is available) so a
   * huge wait cannot round below the saturation boundary; floating durations
   * are bounded in long double before narrowing. */
  template <typename Rep, typename Period>
  [[nodiscard]] auto
  timeout(std::chrono::duration<Rep, Period> wait) const -> recipe {
    using clock_duration = std::chrono::steady_clock::duration;
    using clock_time = std::chrono::steady_clock::time_point;
    using rep = typename clock_duration::rep;
    const clock_time now = std::chrono::steady_clock::now();
    const rep now_count = now.time_since_epoch().count();
    const rep max_count = clock_time::max().time_since_epoch().count();
    rep absolute = 0;
    if (!detail::relative_deadline(now_count, max_count, wait, absolute)) {
      return deadline(now);
    }
    return deadline(clock_time(clock_duration(absolute)));
  }

  /* A by-value stop token owns its shared state; it cannot dangle. */
  [[nodiscard]] auto stop_token(fluent::stop_token token) const -> recipe {
    recipe next(*this);
    next.plan_.stop = std::move(token);
    return next;
  }

  /* The predicate is checked between receive attempts, never inside an
   * action.  It is copied per terminal; captured references remain the
   * caller's responsibility. */
  [[nodiscard]] auto
  stop_when(std::function<bool()> predicate) const -> recipe {
    recipe next(*this);
    next.plan_.stop_when = std::move(predicate);
    /* `next` is returned by value: the defaulted move constructor transfers
     * plan_ (including the std::function), so no address of `next` escapes.
     * LLVM 23's analyzer reports this as a stack escape. */
    // NOLINTNEXTLINE(clang-analyzer-core.StackAddressEscape): value return
    return next;
  }

  /* Blocking terminal: backs off on empty until take/stop/fault. */
  template <typename Action>
  [[nodiscard]] auto
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, borrow_ref &> contract
  for_each_borrowed(Action &&action) const & -> drain_result {
    static_assert(std::is_invocable_v<Action &, borrow_ref &>,
                  "for_each_borrowed action must take fluent::borrow_ref&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, borrow_ref &>, flow>,
        "for_each_borrowed action must return fluent::flow");
    detail::plan execution = plan_;
    return execution.run(action, true);
  }

  template <typename Action>
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, borrow_ref &> contract
  [[nodiscard]] auto for_each_borrowed(Action &&action) && -> drain_result {
    static_assert(std::is_invocable_v<Action &, borrow_ref &>,
                  "for_each_borrowed action must take fluent::borrow_ref&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, borrow_ref &>, flow>,
        "for_each_borrowed action must return fluent::flow");
    detail::plan execution = std::move(plan_);
    return execution.run(action, true);
  }

  /*
   * Non-blocking terminal.  With no explicit attempt_budget, at most
   * capacity() + 1 receive calls are made: one full queue plus an empty
   * observation.  An empty observation ends the scan.
   */
  template <typename Action>
  [[nodiscard]] auto
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, borrow_ref &> contract
  try_for_each_borrowed(Action &&action) const & -> drain_result {
    static_assert(std::is_invocable_v<Action &, borrow_ref &>,
                  "try_for_each_borrowed action must take "
                  "fluent::borrow_ref&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, borrow_ref &>, flow>,
        "try_for_each_borrowed action must return fluent::flow");
    detail::plan execution = plan_;
    return execution.run(action, false);
  }

  template <typename Action>
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, borrow_ref &> contract
  [[nodiscard]] auto try_for_each_borrowed(Action &&action) && -> drain_result {
    static_assert(std::is_invocable_v<Action &, borrow_ref &>,
                  "try_for_each_borrowed action must take "
                  "fluent::borrow_ref&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, borrow_ref &>, flow>,
        "try_for_each_borrowed action must return fluent::flow");
    detail::plan execution = std::move(plan_);
    return execution.run(action, false);
  }

  /*
   * Disposition terminals.  The action receives a disposition_borrow and
   * returns a disposition.  Ack releases and continues; ack_and_stop releases
   * and returns stopped; requeue republishes the same payload as a new event
   * and returns requeued, or cleanup_failure when the native requeue fails.
   * A callback exception releases once and propagates.  Requeue can make
   * take_satisfied true because matches already count the invocation.
   */
  template <typename Action>
  [[nodiscard]] auto
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, disposition_borrow &> contract
  for_each_disposition(Action &&action) const & -> drain_result {
    static_assert(std::is_invocable_v<Action &, disposition_borrow &>,
                  "for_each_disposition action must take "
                  "fluent::disposition_borrow&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, disposition_borrow &>,
                       disposition>,
        "for_each_disposition action must return fluent::disposition");
    detail::plan execution = plan_;
    return execution.run_disposition(action, true);
  }

  template <typename Action>
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, disposition_borrow &> contract
  [[nodiscard]] auto for_each_disposition(Action &&action) && -> drain_result {
    static_assert(std::is_invocable_v<Action &, disposition_borrow &>,
                  "for_each_disposition action must take "
                  "fluent::disposition_borrow&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, disposition_borrow &>,
                       disposition>,
        "for_each_disposition action must return fluent::disposition");
    detail::plan execution = std::move(plan_);
    return execution.run_disposition(action, true);
  }

  template <typename Action>
  [[nodiscard]] auto
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, disposition_borrow &> contract
  try_for_each_disposition(Action &&action) const & -> drain_result {
    static_assert(std::is_invocable_v<Action &, disposition_borrow &>,
                  "try_for_each_disposition action must take "
                  "fluent::disposition_borrow&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, disposition_borrow &>,
                       disposition>,
        "try_for_each_disposition action must return "
        "fluent::disposition");
    detail::plan execution = plan_;
    return execution.run_disposition(action, false);
  }

  template <typename Action>
  [[nodiscard]] auto
  // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward): the action is intentionally passed as an lvalue; the private plan invokes it as an lvalue, matching the is_invocable_v<Action &, disposition_borrow &> contract
  try_for_each_disposition(Action &&action) && -> drain_result {
    static_assert(std::is_invocable_v<Action &, disposition_borrow &>,
                  "try_for_each_disposition action must take "
                  "fluent::disposition_borrow&");
    static_assert(
        std::is_same_v<std::invoke_result_t<Action &, disposition_borrow &>,
                       disposition>,
        "try_for_each_disposition action must return "
        "fluent::disposition");
    detail::plan execution = std::move(plan_);
    return execution.run_disposition(action, false);
  }

  [[nodiscard]] auto valid() const noexcept -> bool {
    return plan_.channel_state != nullptr && !plan_.channel_state->forked();
  }

private:
  friend class channel;

  explicit recipe(detail::plan execution) noexcept
      : plan_(std::move(execution)) {}

  [[nodiscard]] auto
  keep_if_length_at_least_u64(std::uint64_t minimum) const -> recipe {
    recipe next(*this);
    next.plan_.min_length = next.plan_.min_length.has_value()
                                ? std::max(*next.plan_.min_length, minimum)
                                : minimum;
    return next;
  }

  detail::plan plan_;
};

/*
 * Separate fluent channel.  It never adopts a raw mpmc::shm::channel; it owns
 * a shared state and connects through the same C entry point and validation
 * rules.  Move-only.  A moved-from or default-constructed channel is invalid,
 * and consume() on it yields an invalid recipe.
 */
class [[nodiscard]] channel {
public:
  channel() noexcept = default;
  ~channel() = default;

  channel(const channel &) = delete;
  auto operator=(const channel &) -> channel & = delete;
  channel(channel &&) noexcept = default;
  auto operator=(channel &&other) noexcept -> channel & {
    if (this != &other) {
      state_ = std::move(other.state_);
    }
    return *this;
  }

  /* Throws mpmc::shm::error with the C status on failure. */
  [[nodiscard]] static auto connect(std::string_view name,
                                    config cfg) -> channel {
    auto opened = open(name, cfg);
    if (opened.first != status::ok) {
      throw mpmc::shm::error(opened.first);
    }
    channel result;
    result.state_ = std::move(opened.second);
    return result;
  }

  /*
   * Non-throwing connect.  Returns status::invalid when `out` is already
   * connected and current.  A forked `out` is closed and replaced.
   * Allocation failure is reported as status::no_space and leaves `out`
   * invalid.
   */
  [[nodiscard]] static auto try_connect(std::string_view name, config cfg,
                                        channel &out) noexcept -> status {
    if (out.state_) {
      if (!out.state_->forked()) {
        return status::invalid;
      }
      out.state_.reset();
    }
    try {
      auto opened = open(name, cfg);
      if (opened.first != status::ok) {
        return opened.first;
      }
      out.state_ = std::move(opened.second);
      return status::ok;
    } catch (...) {
      return status::no_space;
    }
  }

  /* Convenience form; nullopt on any failure. */
  [[nodiscard]] static auto
  try_connect(std::string_view name,
              config cfg) noexcept -> std::optional<channel> {
    channel out;
    if (try_connect(name, cfg, out) != status::ok) {
      return std::nullopt;
    }
    return out;
  }

  /*
   * Mark a channel for retirement using the same name rules as the C API.
   * As in C, do not remove concurrently with another use of the same handle.
   */
  [[nodiscard]] static auto remove(std::string_view name) noexcept -> status {
    std::array<char, MPMC_SHM_NAME_MAX + 1> c_name{};
    if (!mpmc::shm::detail::copy_name(name, c_name.data(), c_name.size())) {
      return status::invalid_name;
    }
    return mpmc::shm::to_status(mpmc_shm_remove(c_name.data(), nullptr));
  }

  /*
   * Generation-fenced retirement.  A different generation returns
   * status::mismatch and is left untouched; a missing name returns
   * status::not_found.  This fences cooperating supervisors, not an external
   * unlink-and-replace race.
   */
  [[nodiscard]] static auto
  remove_if_generation(std::string_view name,
                       nonce expected) noexcept -> status {
    std::array<char, MPMC_SHM_NAME_MAX + 1> c_name{};
    if (!mpmc::shm::detail::copy_name(name, c_name.data(), c_name.size())) {
      return status::invalid_name;
    }
    mpmc_shm_nonce c_nonce{};
    c_nonce.lo = expected.lo;
    c_nonce.hi = expected.hi;
    return mpmc::shm::to_status(
        mpmc_shm_remove_if_generation(c_name.data(), c_nonce, nullptr));
  }

  [[nodiscard]] auto valid() const noexcept -> bool {
    return state_ != nullptr && !state_->forked();
  }

  [[nodiscard]] auto consume() const noexcept -> recipe {
    return recipe(detail::plan(state_));
  }

  [[nodiscard]] auto capacity() const noexcept -> std::uint64_t {
    return state_ ? state_->capacity : 0;
  }

  [[nodiscard]] auto slot_size() const noexcept -> std::uint64_t {
    return state_ ? state_->slot_size : 0;
  }

  [[nodiscard]] auto generation() const noexcept -> nonce {
    return state_ ? state_->generation : nonce{};
  }

  /* Retained pinned handles; lifecycle diagnostics only. */
  [[nodiscard]] auto outstanding() const noexcept -> std::uint64_t {
    return state_ ? state_->pinned.load(std::memory_order_relaxed) : 0;
  }

  /* Failed or abandoned slot dispositions observed by terminals, pins, and
   * destructors, including a token abandoned after a fork. */
  [[nodiscard]] auto recycle_failures() const noexcept -> std::uint64_t {
    return state_ ? state_->recycle_failures.load(std::memory_order_relaxed)
                  : 0;
  }

private:
  static auto open(std::string_view name, config cfg)
      -> std::pair<status, std::shared_ptr<detail::state>> {
    std::array<char, MPMC_SHM_NAME_MAX + 1> c_name{};
    if (!mpmc::shm::detail::copy_name(name, c_name.data(), c_name.size())) {
      return {status::invalid_name, nullptr};
    }

    mpmc_shm_config native_config{};
    native_config.size = static_cast<std::uint32_t>(sizeof(native_config));
    native_config.slots = cfg.slots;
    native_config.slot_size = cfg.slot_size;
    native_config.peers = static_cast<std::uint32_t>(cfg.trust);

    /* Connect first: the C entry point fails with UNSUPPORTED when the fork
     * handler could not be registered, before creating or attaching any
     * object, so a successful handle implies a readable epoch. */
    mpmc_shm_status error_status = MPMC_SHM_INVALID;
    mpmc_shm *handle =
        mpmc_shm_connect(c_name.data(), &native_config, &error_status);
    if (handle == nullptr) {
      return {mpmc::shm::to_status(error_status), nullptr};
    }
    const volatile std::uint64_t *epoch = mpmc_shm_fork_epoch();
    const std::uint64_t epoch_value = *epoch;

    try {
      const mpmc_shm_nonce raw_generation = mpmc_shm_generation(handle);
      auto made = std::make_shared<detail::state>(
          handle,
          detail::channel_extent{mpmc_shm_capacity(handle),
                                 mpmc_shm_slot_size(handle)},
          nonce{raw_generation.lo, raw_generation.hi}, epoch, epoch_value);
      return {status::ok, std::move(made)};
    } catch (...) {
      mpmc_shm_close(handle);
      throw;
    }
  }

  std::shared_ptr<detail::state> state_;
};

} /* namespace mpmc::shm::fluent */

#endif /* MPMC_SHM_FLUENT_HPP */
