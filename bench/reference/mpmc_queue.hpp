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
#ifndef MPMC_REFERENCE_MPMC_QUEUE_HPP // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define MPMC_REFERENCE_MPMC_QUEUE_HPP

/*
 * ANALYSIS-ONLY AND UN-LINKABLE, NOT THE REFERENCE IMPLEMENTATION.
 *
 * bench/compare.cpp compares this repository's queue with the external
 * `mpmc-queue` C++ reference.  That checkout is not vendored, so clang-tidy
 * and CodeQL could not parse the historical comparison file.  This header
 * supplies only the reference interface that bench/compare.cpp names:
 * `mpmc::mpmc_queue<T, N, Index>`.  The members are declarations with no
 * definitions at all, so instantiating this interface compiles but a program
 * that calls it cannot link.  The comparison's "ours" side is `mpmc::queue`,
 * which the real `mpmc.h` already defines, so the stub must not redefine it.
 *
 * The header refuses to compile unless MPMC_REFERENCE_ANALYSIS_ONLY is
 * defined.  Only the clang-tidy profile in tools/clang_tidy.py and the
 * CodeQL-only `//bench:compare` analysis library define that macro.  A real
 * comparison must use the pinned external checkout's include directory, as
 * documented in bench/compare.cpp; a runnable benchmark target must never
 * define the macro or link this stub.  Numbers produced from this header are
 * invented placeholders, not measurements of the reference queue.
 */
#ifndef MPMC_REFERENCE_ANALYSIS_ONLY
#error "un-linkable analysis-only stub; define MPMC_REFERENCE_ANALYSIS_ONLY"
#endif
#include <cstddef>

namespace mpmc {

template <class T, std::size_t N, class Index> class mpmc_queue {
public:
  auto try_push(const T &) -> bool;
  auto try_pop(T &) -> bool;
};

} // namespace mpmc

#endif /* MPMC_REFERENCE_MPMC_QUEUE_HPP */
