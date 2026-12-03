/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
/*
 * ANALYSIS-ONLY SHIM, NOT THE REFERENCE IMPLEMENTATION.
 *
 * bench/compare.cpp includes the reference queue as <mpmc/mpmc_queue.hpp>.
 * This forwarding header lets that qualified include resolve under
 * -Ibench/reference.  The stub itself lives one directory up; see
 * bench/reference/mpmc_queue.hpp.  Neither file is part of the real benchmark
 * build or its documented compile line; the manual `//bench:compare` library
 * uses them only to compile bench/compare.cpp for CodeQL extraction.
 */
#include "../mpmc_queue.hpp" // IWYU pragma: export
