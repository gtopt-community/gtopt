/**
 * @file      junction_lp.hpp
 * @brief     Header for junction linear programming formulation
 * @date      Tue Jul 29 23:08:29 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the linear programming formulation for junctions in power
 * system optimization models. It handles flow balance constraints and optional
 * drain effects at network connection points.
 *
 * @details The JunctionLP class extends ObjectLP to provide:
 * - Flow balance constraints for each scenario/stage combination
 * - Modeling of energy drain/loss effects
 * - Integration with the overall system LP formulation
 *
 * @see Junction for the base junction data structure
 * @see ObjectLP for the base LP object functionality
 */

#pragma once

#include <gtopt/junction.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

/**
 * @class JunctionLP
 * @brief Linear programming formulation for power system junctions
 *
 * @details This class provides the LP formulation for network junctions,
 * including:
 * - Flow balance constraints (Kirchhoff's current law)
 * - Optional drain/loss terms
 * - Scenario/stage specific constraint indexing
 *
 * The class inherits from ObjectLP<Junction> to provide basic LP object
 * functionality while adding junction-specific constraints.
 */
class JunctionLP : public ObjectLP<Junction>
{
public:
  static constexpr std::string_view BalanceName {"balance"};
  static constexpr std::string_view DrainName {"drain"};

  /**
   * @brief Construct a JunctionLP from input data
   * @param ic Input context providing system-wide parameters
   * @param pjunction Junction data to model
   */
  explicit JunctionLP(const Junction& pjunction, const InputContext& ic)
      : ObjectLP<Junction>(pjunction, ic, Element::class_name)
  {
  }

  /// @return Reference to the underlying junction data
  [[nodiscard]]
  constexpr auto&& junction(this auto&& self) noexcept
  {
    return self.object();
  }

  /// @return Whether this junction has drainage enabled
  [[nodiscard]] constexpr auto drain() const noexcept
  {
    return junction().drain.value_or(false);
  }

  /**
   * @brief Add junction constraints to the linear program
   * @param sc       System context containing model parameters
   * @param scenario Current scenario LP object.
   * @param stage    Current stage LP object.
   * @param lp       Linear program to modify
   * @return true if successful, false otherwise
   */
  bool add_to_lp(const SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  /**
   * @brief Add junction results to output context
   * @param out Output context to populate
   * @return true if successful, false otherwise
   */
  bool add_to_output(OutputContext& out) const;

  /**
   * @brief Get balance constraint rows for a scenario/stage combination
   * @param scenario Scenario identifier
   * @param stage Stage identifier
   * @return Const reference to the balance constraint rows
   */
  [[nodiscard]] const auto& balance_rows_at(const ScenarioLP& scenario,
                                            const StageLP& stage) const
  {
    return balance_rows.at({scenario.uid(), stage.uid()});
  }

  /// Non-throwing `balance_rows_at`: nullptr when (scenario, stage) was
  /// not built (junction inactive in the stage).  See `active_ref.hpp`.
  [[nodiscard]] const BIndexHolder<RowIndex>* find_balance_rows(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = balance_rows.find({scenario.uid(), stage.uid()});
    return it != balance_rows.end() ? &it->second : nullptr;
  }

  /**
   * @brief Get drain variable columns for a scenario/stage combination
   * @param scenario Scenario identifier
   * @param stage Stage identifier
   * @return Const reference to the drain variable columns
   */
  [[nodiscard]] const auto& drain_cols_at(const ScenarioLP& scenario,
                                          const StageLP& stage) const
  {
    // `drain_cols[st_key]` is only inserted by `add_to_lp` when the
    // junction's `drain()` is enabled.  Use the shared
    // `find_or_empty_inner` helper so non-draining junctions return
    // an empty inner map instead of throwing — pre-fix the throw
    // manifested as a NULL-deref during cascade level transitions.
    return find_or_empty_inner(drain_cols, scenario, stage);
  }

  /// Spill O&M data of the reservoir whose junction this is (nullopt
  /// when none).  Resolved on the first `add_to_lp` call, so it is
  /// available to the waterways leaving this junction (built after it).
  [[nodiscard]] const std::optional<SpillOmRef>& spill_om() const noexcept
  {
    return m_spill_om_;
  }

private:
  void resolve_spill_om(const SystemContext& sc);

  std::optional<SpillOmRef> m_spill_om_ {};
  bool m_spill_om_resolved_ {false};
  STBIndexHolder<RowIndex> balance_rows;  ///< Balance constraint row indices
  STBIndexHolder<ColIndex> drain_cols;  ///< Drain variable column indices
  /// Blocks of a drain with zero capacity, no column (`lp_reduction`).
  ZeroCells zero_cells_;
};

using JunctionLPId = ObjectId<class JunctionLP>;
using JunctionLPSId = ObjectSingleId<class JunctionLP>;

// Pin the data-struct constant value so an accidental rename of the
// `Junction::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Junction"`).
static_assert(JunctionLP::Element::class_name == LPClassName {"Junction"},
              "Junction::class_name must remain \"Junction\"");

}  // namespace gtopt
