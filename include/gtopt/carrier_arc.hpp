/**
 * @file      carrier_arc.hpp
 * @brief     Arc and column of a conversion between two carrier nodes
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Plain data shared by CarrierConverterLP and CarrierProcessLP; the
 * lossless-mode logic is in carrier_loop.hpp.
 */

#pragma once

#include <gtopt/basic_types.hpp>
#include <gtopt/carrier.hpp>
#include <gtopt/sparse_col.hpp>

namespace gtopt
{

/// The two nodes of a conversion with one input and one output.
struct CarrierArc
{
  Carrier from_carrier {};
  Uid from {unknown_uid};
  Carrier to_carrier {};
  Uid to {unknown_uid};

  [[nodiscard]] constexpr CarrierArc reversed() const noexcept
  {
    return {
        .from_carrier = to_carrier,
        .from = to,
        .to_carrier = from_carrier,
        .to = from,
    };
  }
  friend constexpr bool operator==(const CarrierArc&,
                                   const CarrierArc&) = default;
};

/// Column of a conversion in a block: draws `input` and gives `output`
/// per unit.
struct CarrierLoopColumn
{
  ColIndex col;
  double input {1.0};
  double output {1.0};

  [[nodiscard]] constexpr double rate() const noexcept
  {
    return output / input;
  }
};

/// A conversion carried by the negative part of the column of another one:
/// `flow = ratio · max(−lead, 0)`.
struct CarrierLoopFold
{
  ColIndex lead;
  double ratio {1.0};
};

}  // namespace gtopt
