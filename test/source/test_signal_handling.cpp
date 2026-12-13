// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_signal_handling.cpp
 * @brief     `SignalHandling` in its standalone header
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The enum moved from planning_enums.hpp to signal_handling.hpp so that
 * signal_manager.hpp needs no planning header.  Names, values and the
 * option spelling must stay exactly the former ones (JSON / CLI /
 * options catalog).  The include-closure check lives in
 * tools/test_generic_infra_headers.py.
 */

#include <cstdint>
#include <type_traits>

#include <doctest/doctest.h>
#include <gtopt/enum_option.hpp>
#include <gtopt/signal_handling.hpp>

using namespace gtopt;

TEST_CASE("SignalHandling: names, values and round trip")  // NOLINT
{
  static_assert(
      std::is_same_v<std::underlying_type_t<SignalHandling>, std::uint8_t>);
  static_assert(static_cast<int>(SignalHandling::graceful) == 0);
  static_assert(static_cast<int>(SignalHandling::os) == 1);

  CHECK(signal_handling_entries.size() == 2);
  CHECK(enum_name(SignalHandling::graceful) == "graceful");
  CHECK(enum_name(SignalHandling::os) == "os");
  CHECK(enum_from_name<SignalHandling>("graceful") == SignalHandling::graceful);
  CHECK(enum_from_name<SignalHandling>("os") == SignalHandling::os);
  // lookup is case-insensitive (enum_option.hpp), as before the move
  CHECK(enum_from_name<SignalHandling>("OS") == SignalHandling::os);
  CHECK_FALSE(enum_from_name<SignalHandling>("sigterm").has_value());
  CHECK_FALSE(enum_from_name<SignalHandling>("").has_value());
  // default-constructed value is the default mode
  CHECK(SignalHandling {} == SignalHandling::graceful);
}
