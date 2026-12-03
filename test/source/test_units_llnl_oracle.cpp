// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_units_llnl_oracle.cpp
 * @brief     LLNL/units as an independent oracle for the unit catalog
 *
 * Every catalog entry carries an explicit LLNL/units expression
 * (`llnl`); its multiplier and base-unit vector must match the catalog
 * factor and dimension.  Built only with GTOPT_TEST_UNITS_ORACLE (CPM
 * test-only dependency) and kept out of the unity batches: LLNL's
 * top-level namespace `units` would clash with `gtopt::units` under
 * another file's `using namespace gtopt;`.  No `using namespace` here.
 */

#ifdef GTOPT_HAVE_LLNL_UNITS

#  include <cstddef>
#  include <string_view>

#  include <doctest/doctest.h>
#  include <gtopt/units.hpp>
#  include <units/units.hpp>

TEST_CASE(
    "units - LLNL/units oracle agrees with every catalog entry")  // NOLINT
{
  namespace ll = ::units;
  const auto& cat = gtopt::units::UnitCatalog::instance();

  // Catalog base dimension → LLNL base unit.
  const auto llnl_base = [](std::string_view name) -> ll::precise_unit
  {
    if (name == "length") {
      return ll::precise::m;
    }
    if (name == "mass" || name == "emission") {
      return ll::precise::kg;
    }
    if (name == "time") {
      return ll::precise::s;
    }
    if (name == "current") {
      return ll::precise::A;
    }
    if (name == "temperature") {
      return ll::precise::K;
    }
    if (name == "angle") {
      return ll::precise::rad;
    }
    if (name == "currency") {
      return ll::precise::currency;
    }
    return ll::precise::invalid;
  };

  std::size_t checked = 0;
  std::size_t skipped = 0;
  for (const auto& e : cat.entries()) {
    if (e.llnl.empty()) {
      // only a currency without a fixed LLNL mapping may skip the oracle
      CAPTURE(e.symbol);
      bool currency_only = true;
      for (std::size_t i = 0; i < cat.base_dimensions().size(); ++i) {
        if (e.dimension.exponents.at(i) != 0
            && !cat.base_dimensions()[i].name.starts_with("currency"))
        {
          currency_only = false;
        }
      }
      CHECK(currency_only);
      ++skipped;
      continue;
    }
    CAPTURE(e.symbol);
    CAPTURE(e.llnl);
    ll::precise_unit expected = ll::precise::one;
    for (std::size_t i = 0; i < cat.base_dimensions().size(); ++i) {
      const int n = e.dimension.exponents.at(i);
      if (n != 0) {
        expected = expected * llnl_base(cat.base_dimensions()[i].name).pow(n);
      }
    }
    const auto got = ll::unit_from_string(e.llnl);
    REQUIRE(ll::is_valid(got));
    const auto gb = got.base_units();
    const auto eb = expected.base_units();
    CHECK(gb.meter() == eb.meter());
    CHECK(gb.kg() == eb.kg());
    CHECK(gb.second() == eb.second());
    CHECK(gb.ampere() == eb.ampere());
    CHECK(gb.kelvin() == eb.kelvin());
    CHECK(gb.radian() == eb.radian());
    CHECK(gb.currency() == eb.currency());
    CHECK(got.multiplier() == doctest::Approx(e.factor).epsilon(1e-12));
    ++checked;
  }
  // Everything but the currencies without a fixed LLNL mapping.
  CHECK(checked + skipped == cat.entries().size());
  CHECK(skipped <= 2);
}

#endif  // GTOPT_HAVE_LLNL_UNITS
