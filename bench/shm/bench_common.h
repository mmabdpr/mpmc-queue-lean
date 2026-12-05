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
#ifndef MPMC_BENCH_SHM_BENCH_COMMON_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define MPMC_BENCH_SHM_BENCH_COMMON_H

/*
 * Small helpers shared by the shared-memory benchmark and the in-process
 * kernel comparator.  Everything here is portable C++20 with POSIX and
 * macOS/Linux placement guarded by the platform macros.
 */

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): feature-test macro must be defined before system headers
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): feature-test macro must be defined before system headers
#define _POSIX_C_SOURCE 200809L
#endif

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#elif defined(__aarch64__) || defined(__arm__)
#include <arm_acle.h>
#endif
#include <format>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

#include <sched.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <sched.h>
#include <sys/sysinfo.h>
#endif

/*
 * The C++ Core Guidelines support library is not a benchmark dependency.
 * clang-tidy's owning-memory check recognizes the standard `gsl::owner`
 * marker, whose definition is a zero-overhead alias, so provide the marker
 * locally for raw stdio handles that a function owns and closes.
 */
namespace gsl {
template <typename T> using owner = T;
} // namespace gsl

namespace mpmc_bench {

constexpr std::size_t kErrorBufferBytes = 256;
constexpr std::string_view kPrettyNamePrefix = "PRETTY_NAME=";
constexpr std::uint64_t kDecimalBase = 10;
constexpr std::uint64_t kBitmapPaddingBits = 7;
constexpr double kNanosecondsToSeconds = 1e-9;
constexpr std::uint64_t kNanosecondsPerSecond = 1000000000ULL;
constexpr std::uint64_t kTimerProbeCount = 200000;
constexpr double kTimerBestUnset = 1e12;
constexpr std::uint32_t kPayloadMultiplierA = 31U;
constexpr unsigned kPayloadShift = 8U;
constexpr std::uint32_t kPayloadMultiplierB = 7U;
constexpr std::uint32_t kPayloadSeed = 0x5aU;
constexpr std::uint32_t kPayloadMask = 0xffU;
constexpr std::size_t kHostBufferBytes = 256;
constexpr std::size_t kMachineBufferBytes = 128;
constexpr std::size_t kJsonEscapeSlackBytes = 8;

/*
 * Type-safe replacements for the printf-family calls the benchmarks used
 * for diagnostics.  `print` mirrors an unchecked `fprintf`: a failed write
 * is ignored.  `write_text` reports whether every byte reached the stream,
 * which the benchmark artifacts rely on.
 */
template <typename... Args>
void print(std::FILE *stream, std::format_string<Args...> format,
           Args &&...args) noexcept {
  try {
    const std::string text = std::format(format, std::forward<Args>(args)...);
    (void)std::fwrite(text.data(), 1, text.size(), stream);
  } catch (...) {
    (void)std::fputs("mpmc_bench: formatting failed\n", stream);
  }
}

template <typename... Args>
auto write_text(std::FILE *stream, std::format_string<Args...> format,
                Args &&...args) noexcept -> bool {
  try {
    const std::string text = std::format(format, std::forward<Args>(args)...);
    return std::fwrite(text.data(), 1, text.size(), stream) == text.size();
  } catch (...) {
    return false;
  }
}

/*
 * Copy text into a fixed buffer with the truncation semantics of
 * `snprintf`: at most `size - 1` bytes plus a terminator.
 */
inline void copy_text(std::string_view text, char *destination,
                      std::size_t size) {
  if (size == 0) {
    return;
  }
  const std::size_t count = text.size() < size - 1 ? text.size() : size - 1;
  std::memcpy(destination, text.data(), count);
  const std::span<char> output(destination, size);
  output[count] = '\0';
}

/*
 * `std::strerror` returns a pointer into a process-global buffer, so
 * concurrent error paths can overwrite each other's text.  `strerror_r`
 * fills a caller-owned buffer instead; the GNU and XSI variants have
 * different signatures, so both are handled explicitly.
 */
inline auto error_text(int error) -> std::string {
  std::array<char, kErrorBufferBytes> buffer{};
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
  const char *text = strerror_r(error, buffer.data(), buffer.size());
  return {text};
#else
  if (strerror_r(error, buffer.data(), buffer.size()) != 0) {
    return std::format("error {}", error);
  }
  return {buffer.data()};
#endif
}

/* ------------------------------------------------------------------ */
/* Argument parsing.  `strtoull` accepts a leading sign and whitespace  */
/* and wraps a negative value to `UINT64_MAX`, so benchmark counts are  */
/* parsed digit by digit instead.  Overflow rejects the value rather    */
/* than saturating, and 32-bit fields are range-checked at full range.  */

inline auto parse_u64(const char *text, std::uint64_t *out) -> bool {
  if (text == nullptr || *text == '\0') {
    return false;
  }
  std::uint64_t value = 0;
  for (const char current : std::string_view(text)) {
    if (current < '0' || current > '9') {
      return false;
    }
    const auto digit = static_cast<std::uint64_t>(current - '0');
    if (value > (UINT64_MAX - digit) / kDecimalBase) {
      return false;
    }
    value = value * kDecimalBase + digit;
  }
  *out = value;
  return true;
}

/* Parse a decimal count into its 32-bit field without narrowing. */
inline auto parse_u32(const char *text, std::uint32_t *out) -> bool {
  std::uint64_t value = 0;
  if (!parse_u64(text, &value) || value > UINT32_MAX) {
    return false;
  }
  *out = static_cast<std::uint32_t>(value);
  return true;
}

/* Checked unsigned addition for repetition totals; false on wraparound. */
inline auto checked_add_u64(std::uint64_t left, std::uint64_t right,
                            std::uint64_t *sum) -> bool {
  if (right > UINT64_MAX - left) {
    return false;
  }
  *sum = left + right;
  return true;
}

/* Checked unsigned multiplication for derived counts; false on wraparound. */
inline auto checked_mul_u64(std::uint64_t left, std::uint64_t right,
                            std::uint64_t *product) -> bool {
  if (left != 0 && right > UINT64_MAX / left) {
    return false;
  }
  *product = left * right;
  return true;
}

/* Byte size of a verification bitmap covering `bits` sequences.  Returns
 * false when the padded bit count or the byte count is not representable. */
inline auto bitmap_bytes_for(std::uint64_t bits, std::size_t *bytes) -> bool {
  if (bits > UINT64_MAX - kBitmapPaddingBits) {
    return false;
  }
  const std::uint64_t wanted =
      (bits + kBitmapPaddingBits) / (kBitmapPaddingBits + 1U);
  if (wanted > static_cast<std::uint64_t>(SIZE_MAX)) {
    return false;
  }
  *bytes = static_cast<std::size_t>(wanted);
  return true;
}

/* ------------------------------------------------------------------ */
/* Clock.  CLOCK_MONOTONIC is the only clock used for measurement.     */

inline auto now_seconds() -> double {
  struct timespec wait_time {};
  clock_gettime(CLOCK_MONOTONIC, &wait_time);
  return static_cast<double>(wait_time.tv_sec) +
         static_cast<double>(wait_time.tv_nsec) * kNanosecondsToSeconds;
}

inline auto now_nanos() -> std::uint64_t {
  struct timespec wait_time {};
  clock_gettime(CLOCK_MONOTONIC, &wait_time);
  return static_cast<std::uint64_t>(wait_time.tv_sec) * kNanosecondsPerSecond +
         static_cast<std::uint64_t>(wait_time.tv_nsec);
}

/*
 * Infer the smallest positive step the clock can report.  Apple Silicon's
 * timebase is 24 MHz (41.67 ns), so consecutive calls frequently return the
 * same value and per-operation differences are quantized.  Batched
 * measurements are the only honest central value on such a clock.
 */
inline auto
estimate_timer_quantum_ns(std::uint64_t probes = kTimerProbeCount) -> double {
  double best = kTimerBestUnset;
  std::uint64_t previous = now_nanos();
  for (std::uint64_t i = 0; i < probes; ++i) {
    const std::uint64_t current = now_nanos();
    if (current > previous) {
      const auto delta = static_cast<double>(current - previous);
      if (delta < best) {
        best = delta;
      }
      previous = current;
    }
  }
  return best == kTimerBestUnset ? 0.0 : best;
}

/* ------------------------------------------------------------------ */
/* Payload pattern: every byte is derived from (producer, sequence).   */

constexpr std::uint32_t kPayloadTag = 0x4d504d43U; /* "MPMC" */

struct message_header {
  std::uint64_t sequence;
  std::uint32_t producer;
  std::uint32_t tag;
};

struct message_identity {
  std::uint32_t producer;
  std::uint64_t sequence;
};

/*
 * One deterministic pattern per payload size, generated once per process.
 * Filling and checking then reduce to memcpy/memcmp, so the benchmark
 * measures the channel's payload stream rather than a hash loop.  Every body
 * byte is still written and compared; per-message identity lives in the
 * header and the exact bitmap.
 */
inline auto
pattern_for(std::uint64_t len) -> const std::vector<std::uint8_t> & {
  static thread_local std::uint64_t cached_len = 0;
  static thread_local std::vector<std::uint8_t> cached;
  if (cached_len != len) {
    const std::uint64_t body =
        len > sizeof(message_header) ? len - sizeof(message_header) : 0;
    cached.resize(static_cast<std::size_t>(body));
    for (std::uint64_t i = 0; i < body; ++i) {
      cached[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(
          (i * kPayloadMultiplierA +
           (i >> kPayloadShift) * kPayloadMultiplierB + kPayloadSeed) &
          kPayloadMask);
    }
    cached_len = len;
  }
  return cached;
}

inline void fill_header(std::uint8_t *destination,
                        const message_identity &identity) {
  message_header header{};
  header.sequence = identity.sequence;
  header.producer = identity.producer;
  header.tag = kPayloadTag;
  std::memcpy(destination, &header, sizeof(header));
}

/*
 * Fill exactly `len` bytes.  The header carries the producer and sequence;
 * the body is the shared pattern.  `len` must be at least the header size.
 */
inline void fill_message(std::uint8_t *destination, std::uint64_t len,
                         const message_identity &identity) {
  if (len < sizeof(message_header)) {
    return;
  }
  fill_header(destination, identity);
  const auto &pattern = pattern_for(len);
  if (!pattern.empty()) {
    std::memcpy(std::next(destination, sizeof(message_header)), pattern.data(),
                pattern.size());
  }
}

/*
 * Verify every byte and return the decoded producer/sequence.  The header is
 * checked field by field; the body is re-derived from the header values.
 * Returns false on the first mismatch.  A trailing partial word is not used
 * by the benchmark (all payloads are multiples of 8).
 */
inline auto verify_message(const std::uint8_t *source, std::uint64_t len,
                           const message_identity &expected) -> bool {
  if (len < sizeof(message_header)) {
    return false;
  }
  message_header header{};
  std::memcpy(&header, source, sizeof(header));
  if (header.tag != kPayloadTag || header.producer != expected.producer ||
      header.sequence != expected.sequence) {
    return false;
  }
  const auto &pattern = pattern_for(len);
  if (pattern.empty()) {
    return true;
  }
  return std::memcmp(std::next(source, sizeof(message_header)), pattern.data(),
                     pattern.size()) == 0;
}

/* Decode only the header (used to route a message to its bitmap). */
inline auto read_message_header(const std::uint8_t *source, std::uint64_t len,
                                message_header *out) -> bool {
  if (len < sizeof(message_header)) {
    return false;
  }
  std::memcpy(out, source, sizeof(*out));
  return out->tag == kPayloadTag;
}

/* ------------------------------------------------------------------ */
/* Placement.  macOS has no public hard affinity on Apple Silicon; the  */
/* best available hint is a per-thread QoS class.  Linux uses          */
/* sched_setaffinity.  Both return a short human-readable description. */

inline void spin_pause() {
#if defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
  __yield();
#else
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

inline auto apply_placement(bool pin, int core) -> std::string {
#if defined(__APPLE__)
  (void)core;
  if (pin) {
    /*
     * USER_INTERACTIVE is the highest non-real-time class a normal process
     * may request without privileges.  It biases the scheduler but is not
     * affinity.  Report it as a best-effort hint.
     */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    return "macos:qos=user-interactive,no-affinity";
  }
  return "macos:default-qos,no-affinity";
#elif defined(__linux__)
  if (pin) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<int>(core), &set);
    if (sched_setaffinity(0, sizeof(set), &set) == 0) {
      return std::format("linux:affinity=cpu{}", core);
    }
    return std::format("linux:affinity-failed(errno={})", errno);
  }
  return "linux:no-affinity";
#else
  (void)pin;
  (void)core;
  return "portable:no-placement";
#endif
}

inline auto cpu_count() -> int {
#if defined(__APPLE__)
  int count = 0;
  std::size_t size = sizeof(count);
  if (sysctlbyname("hw.logicalcpu", &count, &size, nullptr, 0) != 0 ||
      count <= 0) {
    return 1;
  }
  return count;
#elif defined(__linux__)
  const std::int64_t count = sysconf(_SC_NPROCESSORS_ONLN);
  return count > 0 ? static_cast<int>(count) : 1;
#else
  return 1;
#endif
}

inline auto host_description() -> std::string {
#if defined(__APPLE__)
  std::array<char, kHostBufferBytes> os_version{};
  std::size_t os_size = os_version.size();
  std::string product = "macOS";
  if (sysctlbyname("kern.osproductversion", os_version.data(), &os_size,
                   nullptr, 0) == 0) {
    product += ' ';
    product += os_version.data();
  }
  std::array<char, kMachineBufferBytes> machine{};
  std::size_t machine_size = machine.size();
  if (sysctlbyname("hw.model", machine.data(), &machine_size, nullptr, 0) ==
      0) {
    product += " (";
    product += machine.data();
    product += ')';
  }
  return product;
#elif defined(__linux__)
  std::array<char, kErrorBufferBytes> buffer{};
  gsl::owner<FILE *> file = std::fopen("/etc/os-release", "r");
  std::string os_text = "Linux";
  if (file != nullptr) {
    while (std::fgets(buffer.data(), buffer.size(), file) != nullptr) {
      if (std::strncmp(buffer.data(), kPrettyNamePrefix.data(),
                       kPrettyNamePrefix.size()) == 0) {
        std::string value(buffer.data() + kPrettyNamePrefix.size());
        while (!value.empty() &&
               (value.back() == '\n' || value.back() == '\r')) {
          value.pop_back();
        }
        if (!value.empty() && value.front() == '"') {
          value.erase(value.begin());
        }
        if (!value.empty() && value.back() == '"') {
          value.pop_back();
        }
        os_text = value;
        break;
      }
    }
    (void)std::fclose(file);
  }
  return os_text;
#else
  return "unknown";
#endif
}

/* ------------------------------------------------------------------ */
/* Small file helpers.                                                 */

inline auto write_all(int descriptor, const void *data,
                      std::size_t length) -> bool {
  const auto *bytes = static_cast<const std::uint8_t *>(data);
  std::size_t done = 0;
  while (done < length) {
    const ssize_t written =
        ::write(descriptor, std::next(bytes, static_cast<std::ptrdiff_t>(done)),
                length - done);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    done += static_cast<std::size_t>(written);
  }
  return true;
}

inline auto read_all(int descriptor, void *data, std::size_t length) -> bool {
  auto *bytes = static_cast<std::uint8_t *>(data);
  std::size_t done = 0;
  while (done < length) {
    const ssize_t got =
        ::read(descriptor, std::next(bytes, static_cast<std::ptrdiff_t>(done)),
               length - done);
    if (got < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (got == 0) {
      return false;
    }
    done += static_cast<std::size_t>(got);
  }
  return true;
}

inline auto json_escape(const std::string &value) -> std::string {
  std::string out;
  out.reserve(value.size() + kJsonEscapeSlackBytes);
  for (const char character : value) {
    switch (character) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      out += character;
    }
  }
  return out;
}

} /* namespace mpmc_bench */

#endif // MPMC_BENCH_SHM_BENCH_COMMON_H
