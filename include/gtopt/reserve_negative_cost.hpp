/**
 * @file      reserve_negative_cost.hpp
 * @brief     Loud reporting of negative ReserveProvision costs
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `ReserveProvision.allow_negative_cost` accepts a signed `urcost` /
 * `drcost`.  A negative reserve cost PAYS the dispatch for holding
 * reserve: it can buy out-of-merit energy, depress energy prices and
 * give non-physical results (the CEN PCP down-reserve credit −CV·γ⁻
 * keeps thermal units above their minimum at night).  The opt-in exists
 * only to reproduce operator formulations, so every use is reported
 * loudly:
 *
 *  - `validate_planning` logs a multi-line WARN block for the inline
 *    negative costs (count, most negative value, element, block);
 *  - the LP builder tallies every negative block cost it puts in the
 *    objective (file-backed schedules included) in a process-wide tally;
 *  - the run repeats a one-line WARN at the end (after the outputs).
 */

#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace gtopt
{

/// Negative reserve costs seen by the LP builder (process-wide).
struct NegativeReserveCostTally
{
  std::size_t blocks {0};  ///< (provision, direction, block) columns
  std::size_t provisions {0};  ///< distinct provisions
  double min_cost {0.0};  ///< most negative cost [USD/MW·h]
  std::string min_location {};  ///< where the most negative cost is
};

/// Record one negative block cost of provision @p provision_uid.
void record_negative_reserve_cost(int provision_uid,
                                  double cost,
                                  std::string_view location);

/// Snapshot of the process-wide tally.
[[nodiscard]] NegativeReserveCostTally negative_reserve_cost_tally();

/// Clear the tally (start of a run / tests).
void reset_negative_reserve_cost_tally();

/// The multi-line WARN block: @p provisions provisions, @p blocks
/// negative block costs, the most negative @p min_cost at @p where.
void warn_negative_reserve_costs(std::size_t provisions,
                                 std::size_t blocks,
                                 double min_cost,
                                 std::string_view where,
                                 std::string_view stage);

/// The one-line end-of-run repeat (no-op when the tally is empty).
void warn_negative_reserve_costs_summary();

}  // namespace gtopt
