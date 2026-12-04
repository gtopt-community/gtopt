// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_paths.hpp
 * @brief     In-tree paths (cases/, share/gtopt, test/fixtures, checkout
 *            root) for the unit tests
 * @date      2026-12-04
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * With GTOPT_TEST_RUNTIME_PATHS (CMake option, default ON) the
 * GTOPT_TEST_* path macros call gtopt::test::checkout_path(), defined in
 * a configure-time generated .cpp in the build dir.  The absolute
 * checkout path then lives in that one translation unit instead of on
 * every test compile line, so ccache can share the test objects between
 * checkouts.  With the option OFF the macros are string literals passed
 * by CMake as before, and this header adds nothing.
 */

#pragma once

#ifdef GTOPT_TEST_RUNTIME_PATHS

#  include <filesystem>
#  include <string_view>

namespace gtopt::test
{
/// `<checkout>/<rel>`; the checkout root itself when `rel` is empty.
[[nodiscard]] std::filesystem::path checkout_path(std::string_view rel);
}  // namespace gtopt::test

#  define GTOPT_TEST_SHARE_DIR (::gtopt::test::checkout_path("share/gtopt"))
#  define GTOPT_TEST_CASES_DIR (::gtopt::test::checkout_path("cases"))
#  define GTOPT_TEST_FIXTURES_DIR \
    (::gtopt::test::checkout_path("test/fixtures"))
#  ifdef GTOPT_TEST_PRIVATE_TMPDIR
#    define GTOPT_TEST_SOURCE_ROOT (::gtopt::test::checkout_path(""))
#  endif

#endif
