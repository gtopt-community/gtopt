// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      xxhash_x86dispatch.cpp
 * @brief     xxHash 0.8.3 runtime CPU dispatch for XXH3 (x86-64 only)
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Compiles xxHash's own `xxh_x86dispatch.c` (BSD-2-Clause, pinned via
 * CPM) when the CMake option `GTOPT_XXHASH_DISPATCH` is ON on x86-64;
 * empty otherwise (e.g. aarch64, where NEON is chosen at compile time).
 * The dispatcher picks the AVX512 / AVX2 / SSE2 kernel by CPUID at load
 * time and uses function target attributes internally: this TU must be
 * built WITHOUT a global -march, so the binary keeps running on baseline
 * x86-64.  Kept out of the unity batches (its XXH_INLINE_ALL copy of
 * xxhash.h must not meet memory_compress.cpp's) and included from the
 * SYSTEM xxHash source dir, so third-party diagnostics stay out of
 * -Werror / clang-tidy.  Entry points used: `XXH3_64bits_dispatch`,
 * `XXH_featureTest` (see memory_compress.cpp).
 */

#if defined(GTOPT_XXHASH_DISPATCH) && (defined(__x86_64__) || defined(_M_X64))
#  include <xxh_x86dispatch.c>  // NOLINT(bugprone-suspicious-include)
#endif
