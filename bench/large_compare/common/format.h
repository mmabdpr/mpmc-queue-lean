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
#ifndef MPMC_BENCH_LARGE_COMPARE_COMMON_FORMAT_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define MPMC_BENCH_LARGE_COMPARE_COMMON_FORMAT_H

// Type-safe standard output formatting shared by the large-object benchmark.
#include <cstdio>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace large_compare {

/*
 * `print` mirrors an unchecked `fprintf`: a failed write is ignored.
 * `write_text` reports whether every byte reached the stream, which the
 * benchmark artifacts rely on.
 */
template <typename... Args>
void print(std::FILE *stream, std::format_string<Args...> format,
           Args &&...args) noexcept {
  try {
    const std::string text = std::format(format, std::forward<Args>(args)...);
    (void)std::fwrite(text.data(), 1, text.size(), stream);
  } catch (...) {
    (void)std::fputs("large_compare: formatting failed\n", stream);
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

} // namespace large_compare

#endif
