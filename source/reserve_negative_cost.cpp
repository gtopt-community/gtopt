/**
 * @file      reserve_negative_cost.cpp
 * @brief     Loud reporting of negative ReserveProvision costs
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <mutex>
#include <set>
#include <string>
#include <string_view>

#include <gtopt/logging.hpp>
#include <gtopt/reserve_negative_cost.hpp>

namespace
{

struct NegativeCostState
{
  std::mutex mutex;
  gtopt::NegativeReserveCostTally tally;
  std::set<int> provisions;
};

NegativeCostState& negative_cost_state()
{
  static NegativeCostState state;
  return state;
}

}  // namespace

namespace gtopt
{

void record_negative_reserve_cost(int provision_uid,
                                  double cost,
                                  std::string_view location)
{
  auto& st = negative_cost_state();
  const std::scoped_lock lock {st.mutex};
  ++st.tally.blocks;
  st.provisions.insert(provision_uid);
  st.tally.provisions = st.provisions.size();
  if (cost < st.tally.min_cost) {
    st.tally.min_cost = cost;
    st.tally.min_location = std::string {location};
  }
}

NegativeReserveCostTally negative_reserve_cost_tally()
{
  auto& st = negative_cost_state();
  const std::scoped_lock lock {st.mutex};
  return st.tally;
}

void reset_negative_reserve_cost_tally()
{
  auto& st = negative_cost_state();
  const std::scoped_lock lock {st.mutex};
  st.tally = {};
  st.provisions.clear();
}

void warn_negative_reserve_costs(std::size_t provisions,
                                 std::size_t blocks,
                                 double min_cost,
                                 std::string_view where,
                                 std::string_view stage)
{
  SPDLOG_WARN(
      "\n"
      "################################################################\n"
      "##  WARNING: NEGATIVE RESERVE COSTS ({})\n"
      "##  {} ReserveProvision(s), {} block cost(s) < 0 accepted through\n"
      "##  allow_negative_cost; most negative: {:.4g} USD/MW·h at {}.\n"
      "##  A negative reserve cost PAYS the dispatch for holding reserve:\n"
      "##  it can induce out-of-merit dispatch (units held above their\n"
      "##  minimum to earn the credit), depress energy prices and give\n"
      "##  non-physical results.\n"
      "##  This mode exists ONLY to reproduce operator formulations\n"
      "##  (e.g. plexos2gtopt --reserve-pricing cen / --legacy-profile\n"
      "##  cen).  Planning and SDDP studies must use non-negative wear\n"
      "##  (availability) costs.\n"
      "################################################################",
      stage,
      provisions,
      blocks,
      min_cost,
      where);
}

void warn_negative_reserve_costs_summary()
{
  const auto t = negative_reserve_cost_tally();
  if (t.blocks == 0) {
    return;
  }
  SPDLOG_WARN(
      "NEGATIVE RESERVE COSTS in this run: {} provision(s), {} block "
      "cost(s) < 0, min {:.4g} USD/MW·h at {} (allow_negative_cost: "
      "operator-replica mode, results may be non-physical)",
      t.provisions,
      t.blocks,
      t.min_cost,
      t.min_location);
}

}  // namespace gtopt
