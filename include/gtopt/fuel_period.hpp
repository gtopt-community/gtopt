/**
 * @file      fuel_period.hpp
 * @brief     Declared fuel in use of a multi-fuel generator (input data)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A unit that can burn coal or diesel does not switch fuel hour by
 * hour: the operator declares the fuel for periods longer than the
 * dispatch horizon.  ``Generator.fuel_schedule`` is that declaration —
 * a list of switch points ``{stage, block?, fuel_carrier}``: from that
 * (stage, block) on, the unit burns ``fuel_carrier`` (until the next switch
 * point; the first point also covers the periods before it).  Only the
 * generator link of that carrier (``DieselGeneratorLink``,
 * ``CoalGeneratorLink``) draws fuel there and sets the heat rate and
 * the emissions; the other links of the unit are idle.  The dispatch
 * never chooses the fuel.  No schedule = every link draws (one link per
 * unit is the normal case).
 */

#pragma once

#include <compare>
#include <cstddef>
#include <optional>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/carrier.hpp>

namespace gtopt
{

/// One switch point of ``Generator.fuel_schedule``.
struct FuelPeriod
{
  Uid stage {unknown_uid};  ///< First ``Stage`` (uid) of the period
  OptUid block {};  ///< First ``Block`` (uid) inside it; unset = first
  Name fuel_carrier {};  ///< Carrier in use: "coal", "diesel", …
};

/// A switch point resolved to its horizon position: (stage index, block
/// position inside that stage); a point without a block sits before
/// every block of its stage.
struct FuelPeriodPos
{
  std::size_t stage {0};
  std::ptrdiff_t block {-1};  ///< −1 = start of the stage
  Carrier carrier {Carrier::Electric};

  [[nodiscard]] constexpr auto operator<=>(
      const FuelPeriodPos& o) const noexcept
  {
    if (const auto c = stage <=> o.stage; c != 0) {
      return c;
    }
    return block <=> o.block;
  }
  [[nodiscard]] constexpr bool operator==(const FuelPeriodPos& o) const noexcept
  {
    return stage == o.stage && block == o.block;
  }
};

/// The carrier in use at @p at among the switch points @p points, sorted
/// by position (only stage / block of @p at are read); nullopt when
/// there are no switch points.
[[nodiscard]] constexpr std::optional<Carrier> fuel_in_use(
    const std::vector<FuelPeriodPos>& points, const FuelPeriodPos& at) noexcept
{
  if (points.empty()) {
    return std::nullopt;
  }
  Carrier c = points.front().carrier;
  for (const auto& p : points) {
    if (at < p) {
      break;
    }
    c = p.carrier;
  }
  return c;
}

}  // namespace gtopt
