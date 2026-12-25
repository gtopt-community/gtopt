/**
 * @file      pump_lp.hpp
 * @brief     Defines the PumpLP class for linear programming representation
 * @date      Sat Apr 12 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the PumpLP class which provides the linear programming
 * representation of a hydraulic pump, including its constraints and
 * relationships with waterways and demands.
 */
#pragma once

#include <optional>

#include <gtopt/demand_lp.hpp>
#include <gtopt/pump.hpp>
#include <gtopt/waterway_lp.hpp>

namespace gtopt
{

// Forward declaration to avoid circular includes (system_lp.hpp includes
// pump_lp.hpp).
class SystemLP;

/// Single-ID alias for referencing a PumpLP in other LP elements
using PumpLPSId = ObjectSingleId<class PumpLP>;

/// Lossless mode: the turbine that moves the same water the other way as a
/// pump (arc reversed).  Declared outside PumpLP: as a nested struct with
/// default member initializers, `std::optional<Twin>` was instantiated
/// while PumpLP was still incomplete and clang (libstdc++ 16) then judged
/// Twin not default-constructible (`m_twin_.emplace()` failed to compile).
struct PumpLosslessTwin
{
  std::optional<Uid> turbine {};
  /// Plain pair: pump and turbine are one signed flow.
  bool signed_flow {false};
};

/**
 * @brief Linear programming representation of a hydraulic pump
 *
 * This class extends ObjectLP to provide LP-specific functionality for
 * pumps, including:
 * - Conversion rate constraints between electrical power and water flow
 * - Relationships with connected waterways and demands
 * - Output of dual variables for sensitivity analysis
 *
 * The pump constraint links the demand's load column to the waterway's
 * flow column:
 *   pump_power [MW] >= pump_factor [MW/(m³/s)] × pump_flow [m³/s]
 *
 * Or equivalently (as an LP row):
 *   pump_factor × flow - load = 0
 *
 * The row is an equality, so that the pump load is never a free sink of
 * power at a negative price (a load with a floor or a served-energy credit
 * keeps `<= 0`: it may consume without pumping).
 *
 * `model_options.lossless`: the pump converts at the rate of the turbine on
 * the same (reversed) arc, or at 100 % efficiency without one, and the pair
 * is one signed flow on the turbine arc (two columns at that one rate where
 * the pair is not plain, see `twin`).
 */
class PumpLP : public ObjectLP<Pump>
{
public:
  static constexpr std::string_view ConversionName {"conversion"};
  static constexpr std::string_view CapacityName {"capacity"};

  /**
   * @brief Construct a PumpLP from a Pump and input context
   * @param ppump The pump to represent
   * @param ic Input context containing system configuration
   */
  explicit PumpLP(const Pump& ppump, InputContext& ic);

  [[nodiscard]] constexpr auto&& pump(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] auto waterway_sid() const -> WaterwayLPSId
  {
    return WaterwayLPSId {pump().waterway};
  }

  [[nodiscard]] constexpr auto demand_sid() const noexcept
  {
    return DemandLPSId {pump().demand};
  }

  /// @return The pump efficiency [p.u.] for the given stage (default 1.0)
  [[nodiscard]] auto stage_efficiency(StageUid tuid) const -> Real
  {
    return efficiency.at(tuid).value_or(1.0);
  }

  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Access conversion-rate constraint row indices for a (scenario, stage)
  [[nodiscard]] auto conversion_rows_at(const ScenarioLP& scenario,
                                        const StageLP& stage) const
      -> const BIndexHolder<RowIndex>&
  {
    return conversion_rows.at({scenario.uid(), stage.uid()});
  }

  /// Conversion rows of a (scenario, stage), or nullptr when the pump
  /// built none there (inactive) — the tolerant form of
  /// `conversion_rows_at` (see active_ref.hpp).
  [[nodiscard]] const BIndexHolder<RowIndex>* find_conversion_rows(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = conversion_rows.find({scenario.uid(), stage.uid()});
    return it != conversion_rows.end() ? &it->second : nullptr;
  }

  /// Lossless mode: the turbine that moves the same water the other way
  /// (arc reversed), found on first use.
  using Twin = PumpLosslessTwin;
  /// The twin found by `add_to_lp`; empty outside lossless mode.
  [[nodiscard]] const std::optional<Twin>& lossless_twin() const noexcept
  {
    return m_twin_;
  }

private:
  [[nodiscard]] const Twin& twin(const SystemContext& sc);
  std::optional<Twin> m_twin_ {};

  /// The pump's columns of one block and its conversion [MW/(m³/s)].
  struct PumpSide
  {
    ColIndex flow;
    ColIndex load;
    double rate {1.0};
    double capacity {0.0};
  };
  /// Fold the pump of block @p buid into the signed flow of @p turbine;
  /// false (and nothing changed) when the columns do not allow it.
  [[nodiscard]] bool fold_into_turbine(const SystemContext& sc,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       LinearProblem& lp,
                                       const TurbineLP& turbine,
                                       BlockUid buid,
                                       const PumpSide& side) const;

  OptTRealSched pump_factor;
  OptTRealSched efficiency;
  OptTRealSched capacity;

  STBIndexHolder<RowIndex> conversion_rows;
  STBIndexHolder<RowIndex> capacity_rows;
};

// Pin the data-struct constant value so an accidental rename of the
// `Pump::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Pump"`).
static_assert(PumpLP::Element::class_name == LPClassName {"Pump"},
              "Pump::class_name must remain \"Pump\"");

}  // namespace gtopt
