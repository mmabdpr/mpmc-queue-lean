/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
#ifndef MPMC_REFERENCE_MPMC_QUEUE_HPP
#define MPMC_REFERENCE_MPMC_QUEUE_HPP

/*
 * ANALYSIS-ONLY STUB, NOT THE REFERENCE IMPLEMENTATION.
 *
 * bench/compare.cpp compares this repository's queue with the external
 * `mpmc-queue` C++ reference.  That checkout is not vendored, so clang-tidy
 * could not parse the historical comparison file.  This header supplies only
 * the reference interface that bench/compare.cpp names:
 * `mpmc::mpmc_queue<T, N, Index>`.  The bodies are placeholders.  The
 * comparison's "ours" side is `mpmc::queue`, which the real `mpmc.h` already
 * defines, so the stub must not redefine it.
 *
 * Nothing here is compiled by Bazel or by the manual benchmark command in
 * bench/compare.cpp; the real build must use the external reference checkout.
 * This file exists solely so `tools/clang_tidy.py` can analyze the comparison
 * program.  Do not add it to a target or to the documented compile line.
 */
#include <cstddef>

namespace mpmc {

template <class T, std::size_t N, class Index> class mpmc_queue {
public:
  bool try_push(const T &) { return true; }
  bool try_pop(T &) { return true; }
};

} // namespace mpmc

#endif /* MPMC_REFERENCE_MPMC_QUEUE_HPP */
