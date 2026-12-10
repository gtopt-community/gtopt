// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_path_component_names.cpp
 * @brief     unsafe_path_component on every platform: the common rules,
 *            and the Windows file-name rules applied on Windows only
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <doctest/doctest.h>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/platform.hpp>

using namespace gtopt;

TEST_CASE("unsafe_path_component - rules common to every platform")  // NOLINT
{
  for (const auto* const bad : {"", "../up", "/abs", "a/b", "a\\b", ".", ".."})
  {
    CAPTURE(bad);
    CHECK(unsafe_path_component(bad).has_value());
  }
  for (const auto* const good : {"L0", "L0 2node", "level_1", "a.b", "x-y"}) {
    CAPTURE(good);
    CHECK_FALSE(unsafe_path_component(good).has_value());
  }
}

TEST_CASE(  // NOLINT
    "unsafe_path_component - Windows file-name rules on Windows only")
{
  // Names Windows cannot create as a directory (forbidden characters,
  // control characters, a trailing dot or space) or that name a device.
  // Refused on Windows; POSIX keeps accepting them, unchanged.
  for (const auto* const name : {"L0 \"q\"",
                                 "a:b",
                                 "a*",
                                 "a?",
                                 "a|b",
                                 "a<b",
                                 "a>b",
                                 "tab\there",
                                 "lvl.",
                                 "lvl ",
                                 "CON",
                                 "con",
                                 "nul",
                                 "PRN.txt",
                                 "AUX",
                                 "COM1",
                                 "com9",
                                 "LPT1",
                                 "LPT9.log"})
  {
    CAPTURE(name);
    CHECK(unsafe_path_component(name).has_value() == platform::is_windows);
  }
  // Near misses of the device names are ordinary names everywhere.
  for (const auto* const name :
       {"CONSOLE", "COM0", "COM10", "LPT", "NULL", "xCON", "auxiliary"})
  {
    CAPTURE(name);
    CHECK_FALSE(unsafe_path_component(name).has_value());
  }
}
