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
/*
 * ANALYSIS-ONLY AND UN-LINKABLE SHIM, NOT THE REFERENCE IMPLEMENTATION.
 *
 * bench/compare.cpp includes the reference queue as <mpmc/mpmc_queue.hpp>.
 * This forwarding header lets that qualified include resolve under
 * -Ibench/reference.  The stub itself lives one directory up and refuses to
 * compile unless MPMC_REFERENCE_ANALYSIS_ONLY is defined; see
 * bench/reference/mpmc_queue.hpp.  Only the clang-tidy profile and the
 * CodeQL-only `//bench:compare` analysis library define that macro.  Neither
 * file is part of the real benchmark build or its documented compile line.
 * The stub has declarations only, so a program that links against it fails at
 * link time even though the analysis compile succeeds.
 */
#ifndef MPMC_REFERENCE_MPMC_MPMC_QUEUE_HPP // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define MPMC_REFERENCE_MPMC_MPMC_QUEUE_HPP

#include "../mpmc_queue.hpp" // IWYU pragma: export

#endif // MPMC_REFERENCE_MPMC_MPMC_QUEUE_HPP
