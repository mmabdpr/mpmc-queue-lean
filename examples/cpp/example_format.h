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
#ifndef MPMC_EXAMPLES_CPP_EXAMPLE_FORMAT_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define MPMC_EXAMPLES_CPP_EXAMPLE_FORMAT_H

/*
 * The introductory examples are the C++17 baseline, so they cannot use
 * `std::format`.  This header provides the small subset of type-safe
 * formatting they need: `{}` placeholders for integers, characters, strings
 * and C strings, plus fixed-precision and hexadecimal helpers.  It is built
 * on `std::to_chars` and `std::string` and keeps the examples dependency-free.
 */
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace example {

constexpr std::size_t kIntegralTextBytes = 32;
constexpr std::size_t kFixedTextBytes = 64;
constexpr std::size_t kHexDigits = 8;

/* Report a short write the way `fprintf` reports an error: a negative value. */
inline auto write(std::FILE *stream, std::string_view text) -> int {
  return std::fwrite(text.data(), 1, text.size(), stream) == text.size() ? 0
                                                                         : -1;
}

/* Mirrors an unchecked `fprintf`: a failed write is ignored. */
inline void print(std::FILE *stream, std::string_view text) {
  (void)std::fwrite(text.data(), 1, text.size(), stream);
}

namespace detail {

inline void append(std::string &out, std::string_view value) {
  out.append(value);
}

inline void append(std::string &out, const std::string &value) {
  out.append(value);
}

inline void append(std::string &out, const char *value) {
  out.append(value == nullptr ? std::string_view{} : std::string_view{value});
}

inline void append(std::string &out, char value) { out.push_back(value); }

template <typename T> void append(std::string &out, T value) {
  static_assert(std::is_integral_v<T>, "only integral values convert to text");
  std::array<char, kIntegralTextBytes> buffer{};
  const auto result = std::to_chars(buffer.data(), buffer.end(), value);
  if (result.ec != std::errc{}) {
    std::abort();
  }
  out.append(buffer.data(), result.ptr);
}

template <typename T> auto to_hex(T value) -> std::string {
  static_assert(std::is_integral_v<T>, "only integral values convert to text");
  std::array<char, kIntegralTextBytes> buffer{};
  const auto result = std::to_chars(buffer.data(), buffer.end(), value, 16);
  if (result.ec != std::errc{}) {
    std::abort();
  }
  return {buffer.data(), result.ptr};
}

} // namespace detail

/* Replace each `{}` with the next argument, in order. */
template <typename... Args>
auto format(std::string_view pattern, const Args &...args) -> std::string {
  std::string out;
  std::size_t cursor = 0;
  const auto emit = [&](const auto &value) {
    const std::size_t placeholder = pattern.find("{}", cursor);
    if (placeholder == std::string_view::npos) {
      std::abort();
    }
    out.append(pattern.substr(cursor, placeholder - cursor));
    using value_type =
        std::remove_cv_t<std::remove_reference_t<decltype(value)>>;
    if constexpr (std::is_array_v<value_type>) {
      static_assert(
          std::is_same_v<std::remove_cv_t<std::remove_extent_t<value_type>>,
                         char>,
          "only character arrays format as text");
      detail::append(out, static_cast<const char *>(value));
    } else {
      detail::append(out, value);
    }
    cursor = placeholder + 2;
  };
  (emit(args), ...);
  out.append(pattern.substr(cursor));
  return out;
}

/* Fixed-point text with the requested number of fractional digits. */
inline auto fixed(double value, int precision) -> std::string {
  std::array<char, kFixedTextBytes> buffer{};
  const auto result = std::to_chars(buffer.data(), buffer.end(), value,
                                    std::chars_format::fixed, precision);
  if (result.ec != std::errc{}) {
    std::abort();
  }
  return {buffer.data(), result.ptr};
}

/* Lower-case hexadecimal text, without a prefix or padding. */
template <typename T> auto hex(T value) -> std::string {
  return detail::to_hex(value);
}

/* Lower-case hexadecimal zero-padded to eight digits. */
inline auto hex8(std::uint32_t value) -> std::string {
  std::string text = detail::to_hex(value);
  if (text.size() < kHexDigits) {
    text.insert(0, kHexDigits - text.size(), '0');
  }
  return text;
}

/*
 * Copy text into a fixed buffer with the truncation semantics of
 * `snprintf`: at most `N - 1` bytes plus a terminator.
 */
template <std::size_t N>
void copy_text(std::string_view text, std::array<char, N> &destination) {
  if constexpr (N > 0) {
    const std::size_t count = text.size() < N - 1 ? text.size() : N - 1;
    std::memcpy(destination.data(), text.data(), count);
    destination.at(count) = '\0';
  }
}

} // namespace example

#endif
