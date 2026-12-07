/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Timing, histogram, CPU/RSS, and JSON helpers for the comparison harness.
 */

#ifndef LARGE_COMPARE_COMMON_STATS_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_STATS_H

#include "common/format.h"

#include <algorithm>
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
#include <string>
#include <string_view>
#include <vector>

#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <fstream>
#include <sstream>
#endif

namespace large_compare {

inline constexpr std::size_t kErrorBufferBytes = 256;
inline constexpr std::uint64_t kNsPerUs = 1000;
inline constexpr std::uint64_t kRngShiftA = 13;
inline constexpr std::uint64_t kRngShiftB = 7;
inline constexpr std::uint64_t kRngShiftC = 17;
inline constexpr std::uint64_t kP99MinSamples = 1000;
inline constexpr double kP99Quantile = 0.99;
inline constexpr std::size_t kJsonEscapeSlackBytes = 8;
inline constexpr std::size_t kUnicodeEscapeBytes = 8;
inline constexpr int kDefaultPrecision = 6;
inline constexpr double kNsPerSecond = 1e9;
inline constexpr double kBytesPerGiB = 1073741824.0;
inline constexpr unsigned kDecimalBase = 10;
inline constexpr unsigned kHexBase = 16;
inline constexpr unsigned kKibShift = 10;
inline constexpr std::uint64_t kKibBytes = UINT64_C(1) << kKibShift;
inline constexpr std::size_t kProcPathBytes = 64;
inline constexpr int kProcStatFields = 15;
inline constexpr int kProcStatUtimeIndex = 11;
inline constexpr int kProcStatStimeIndex = 12;
inline constexpr unsigned kMibShift = 20;
inline constexpr unsigned kGibShift = 30;
inline constexpr std::uint64_t kHistogramMaxSamples = 4000000;

inline auto now_ns() -> std::uint64_t {
  struct timespec wait_time {};
  clock_gettime(CLOCK_MONOTONIC, &wait_time);
  return static_cast<std::uint64_t>(wait_time.tv_sec) * UINT64_C(1000000000) +
         static_cast<std::uint64_t>(wait_time.tv_nsec);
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
    copy_text(std::format("error {}", error), buffer.data(), buffer.size());
  }
  return {buffer.data()};
#endif
}

inline void spin_pause() {
#if defined(__x86_64__) || defined(__i386__)
  _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
  __yield();
#else
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

struct usage {
  std::uint64_t cpu_ns = 0;
  std::uint64_t rss_bytes = 0;
  bool valid = false;
};

inline auto timeval_ns(const struct timeval &value) -> std::uint64_t {
  return static_cast<std::uint64_t>(value.tv_sec) * UINT64_C(1000000000) +
         static_cast<std::uint64_t>(value.tv_usec) * kNsPerUs;
}

inline auto self_usage() -> usage {
  usage out;
  struct rusage info {};
  if (getrusage(RUSAGE_SELF, &info) != 0) {
    return out;
  }
  out.cpu_ns = timeval_ns(info.ru_utime) + timeval_ns(info.ru_stime);
#if defined(__APPLE__)
  out.rss_bytes = static_cast<std::uint64_t>(info.ru_maxrss);
#else
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): glibc exposes ru_maxrss through an anonymous union
  out.rss_bytes = static_cast<std::uint64_t>(info.ru_maxrss) * kKibBytes;
#endif
  out.valid = true;
  return out;
}

#if defined(__linux__)
inline auto read_linux_pid_usage(pid_t pid, usage &out) -> bool {
  std::array<char, kProcPathBytes> path{};
  copy_text(std::format("/proc/{}/stat", static_cast<std::int64_t>(pid)),
            path.data(), path.size());
  std::ifstream stat(path.data());
  if (!stat) {
    return false;
  }
  std::string line;
  std::getline(stat, line);
  const std::size_t close = line.rfind(')');
  if (close == std::string::npos || close + 2 >= line.size()) {
    return false;
  }
  std::istringstream fields(line.substr(close + 2));
  std::string value;
  std::uint64_t utime = 0;
  std::uint64_t stime = 0;
  for (int index = 0; index < kProcStatFields && fields >> value; ++index) {
    /* After the comm field, field 1 is state. utime/stime are fields 14/15
     * in procfs numbering, so they are the 12th/13th values here. */
    if (index == kProcStatUtimeIndex) {
      utime = std::strtoull(value.c_str(), nullptr, kDecimalBase);
    } else if (index == kProcStatStimeIndex) {
      stime = std::strtoull(value.c_str(), nullptr, kDecimalBase);
    }
  }
  const std::int64_t ticks = sysconf(_SC_CLK_TCK);
  if (ticks <= 0) {
    return false;
  }
  out.cpu_ns = (utime + stime) * UINT64_C(1000000000) /
               static_cast<std::uint64_t>(ticks);
  std::array<char, kProcPathBytes> status_path{};
  copy_text(std::format("/proc/{}/status", static_cast<std::int64_t>(pid)),
            status_path.data(), status_path.size());
  std::ifstream status(status_path.data());
  std::string key;
  while (status >> key) {
    if (key == "VmRSS:") {
      std::uint64_t kib = 0;
      status >> kib;
      out.rss_bytes = kib * kKibBytes;
      break;
    }
    std::string rest;
    std::getline(status, rest);
  }
  out.valid = true;
  return true;
}
#endif

#if defined(__APPLE__)
inline auto mach_ticks_to_ns(std::uint64_t ticks) -> std::uint64_t {
  static mach_timebase_info_data_t info = {0, 0};
  if (info.denom == 0) {
    (void)mach_timebase_info(&info);
  }
  if (info.denom == 0) {
    return ticks;
  }
  return ticks * info.numer / info.denom;
}
#endif

inline auto pid_usage(pid_t pid) -> usage {
  usage out;
#if defined(__linux__)
  (void)read_linux_pid_usage(pid, out);
#elif defined(__APPLE__)
  struct rusage_info_v4 info {};
  std::memset(&info, 0, sizeof(info));
  if (proc_pid_rusage(
          pid, RUSAGE_INFO_V4,
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sysctl rusage_info_t is a void** ABI parameter
          reinterpret_cast<rusage_info_t *>(&info)) == 0) {
    /* These fields are Mach absolute-time ticks, not nanoseconds. */
    out.cpu_ns = mach_ticks_to_ns(info.ri_user_time + info.ri_system_time);
    out.rss_bytes = info.ri_phys_footprint;
    out.valid = true;
  }
#else
  (void)pid;
#endif
  return out;
}

struct histogram {
  std::vector<std::uint64_t> samples;
  std::uint64_t max_samples = kHistogramMaxSamples;
  std::uint64_t observed = 0;
  std::uint64_t maximum = 0;
  std::uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);

  void add(std::uint64_t value) {
    ++observed;
    if (value > maximum) {
      maximum = value;
    }
    if (samples.size() < max_samples) {
      samples.push_back(value);
      return;
    }
    /* Deterministic reservoir sample so a capped histogram stays unbiased. */
    rng ^= rng << kRngShiftA;
    rng ^= rng >> kRngShiftB;
    rng ^= rng << kRngShiftC;
    const std::uint64_t index = rng % observed;
    if (index < max_samples) {
      samples[static_cast<std::size_t>(index)] = value;
    }
  }

  void clear() {
    samples.clear();
    observed = 0;
    maximum = 0;
  }

  [[nodiscard]] auto empty() const -> bool { return observed == 0; }
  [[nodiscard]] auto count() const -> std::size_t {
    return static_cast<std::size_t>(observed);
  }
  [[nodiscard]] auto retained() const -> std::size_t { return samples.size(); }

  [[nodiscard]] auto max() const -> std::uint64_t { return maximum; }

  [[nodiscard]] auto percentile(double quantile) const -> std::uint64_t {
    if (samples.empty()) {
      return 0;
    }
    std::vector<std::uint64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    double clamped = quantile;
    if (clamped < 0.0) {
      clamped = 0.0;
    }
    if (clamped > 1.0) {
      clamped = 1.0;
    }
    const auto index = static_cast<std::size_t>(
        clamped * static_cast<double>(sorted.size() - 1));
    return sorted[index];
  }

  /* p99 is only meaningful with at least 1,000 observations; otherwise max. */
  [[nodiscard]] auto reported_p99() const -> std::uint64_t {
    return observed >= kP99MinSamples ? percentile(kP99Quantile) : max();
  }
};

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
      if (static_cast<unsigned char>(character) <
          static_cast<unsigned char>(' ')) {
        std::array<char, kUnicodeEscapeBytes> buffer{};
        copy_text(std::format("\\u{:04x}",
                              static_cast<unsigned>(
                                  static_cast<unsigned char>(character))),
                  buffer.data(), buffer.size());
        out += buffer.data();
      } else {
        out += character;
      }
    }
  }
  return out;
}

inline auto format_double(double value,
                          int precision = kDefaultPrecision) -> std::string {
  return std::format("{:.{}f}", value, precision);
}

inline auto median_time_ns(std::vector<std::uint64_t> times) -> std::uint64_t {
  if (times.empty()) {
    return 0;
  }
  std::sort(times.begin(), times.end());
  const std::size_t middle = times.size() / 2;
  if (times.size() % 2 == 1) {
    return times[middle];
  }
  return (times[middle - 1] + times[middle]) / 2;
}

inline auto gib_per_second(std::uint64_t bytes,
                           std::uint64_t elapsed_ns) -> double {
  if (elapsed_ns == 0) {
    return 0.0;
  }
  return static_cast<double>(bytes) /
         (static_cast<double>(elapsed_ns) / kNsPerSecond * kBytesPerGiB);
}

inline auto parse_u64_arg(const char *text, bool &succeeded) -> std::uint64_t {
  succeeded = false;
  if (text == nullptr || *text == '\0') {
    return 0;
  }
  char *end = nullptr;
  errno = 0;
  const std::uint64_t value = std::strtoull(text, &end, 0);
  if (errno != 0 || end == text || *end != '\0') {
    return 0;
  }
  succeeded = true;
  return static_cast<std::uint64_t>(value);
}

/*
 * Accept a nonzero decimal or 0x-prefixed hexadecimal stream id. Base-0
 * strtoull would also accept octal, which is too easy to misread in a runner
 * argument, so the digits are checked explicitly here.
 */
inline auto parse_stream_id_arg(const char *text,
                                bool &succeeded) -> std::uint64_t {
  succeeded = false;
  if (text == nullptr || *text == '\0') {
    return 0;
  }
  const std::string_view digits(text);
  std::size_t position = 0;
  bool hexadecimal = false;
  if (digits.size() >= 2 && digits[0] == '0' &&
      (digits[1] == 'x' || digits[1] == 'X')) {
    hexadecimal = true;
    position = 2;
  }
  if (position == digits.size()) {
    return 0;
  }
  const std::uint64_t base = hexadecimal ? kHexBase : kDecimalBase;
  std::uint64_t value = 0;
  for (; position < digits.size(); ++position) {
    const char digit_character = digits[position];
    unsigned digit = 0;
    if (digit_character >= '0' && digit_character <= '9') {
      digit = static_cast<unsigned>(digit_character - '0');
    } else if (hexadecimal && digit_character >= 'a' &&
               digit_character <= 'f') {
      digit = static_cast<unsigned>(digit_character - 'a') + kDecimalBase;
    } else if (hexadecimal && digit_character >= 'A' &&
               digit_character <= 'F') {
      digit = static_cast<unsigned>(digit_character - 'A') + kDecimalBase;
    } else {
      return 0;
    }
    if (value > (UINT64_MAX - digit) / base) {
      return 0;
    }
    value = value * base + digit;
  }
  if (value == 0) {
    return 0;
  }
  succeeded = true;
  return value;
}

inline auto parse_size_arg(const char *text, bool &succeeded) -> std::uint64_t {
  succeeded = false;
  if (text == nullptr || *text < '0' || *text > '9') {
    return 0;
  }
  char *end = nullptr;
  errno = 0;
  const std::uint64_t value = std::strtoull(text, &end, 10);
  if (errno != 0 || end == text || value == 0) {
    return 0;
  }
  const std::string_view suffix(end);
  std::size_t position = 0;
  std::uint64_t multiplier = 1;
  if (position < suffix.size() &&
      (suffix[position] == 'k' || suffix[position] == 'K' ||
       suffix[position] == 'm' || suffix[position] == 'M' ||
       suffix[position] == 'g' || suffix[position] == 'G')) {
    if (suffix[position] == 'g' || suffix[position] == 'G') {
      multiplier = UINT64_C(1) << kGibShift;
    } else if (suffix[position] == 'm' || suffix[position] == 'M') {
      multiplier = UINT64_C(1) << kMibShift;
    } else {
      multiplier = UINT64_C(1) << kKibShift;
    }
    ++position;
  }
  if (position < suffix.size() &&
      (suffix[position] == 'i' || suffix[position] == 'I')) {
    ++position;
  }
  if (position < suffix.size() &&
      (suffix[position] == 'b' || suffix[position] == 'B')) {
    ++position;
  }
  if (position != suffix.size() || value > UINT64_MAX / multiplier) {
    return 0;
  }
  succeeded = true;
  return value * multiplier;
}

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_STATS_H
