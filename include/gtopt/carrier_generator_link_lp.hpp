/**
 * @file      carrier_generator_link_lp.hpp
 * @brief     Shared LP wrapper for the fuel draw of a generator from a
 *            carrier node
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``CarrierGeneratorLinkLP`` stamps the fuel burn of one generator into
 * the balance row of a carrier node, block by block:
 *
 *   node balance row b:  … − Σ_legs coef · col
 *
 * The legs are ``heat_rate · generation`` when the link sets
 * ``heat_rate``, else the generator's own fuel curve through
 * ``generator_fuel_burn_legs`` (scalar ``Generator.heat_rate``,
 * piecewise ``heat_rate_segments``, committed ``noload_fuel · u``) —
 * the same legs as ``Fuel`` offtake and fuel-basis emissions.  No
 * column or row of its own: PAMPL ``fuel`` is the weighted sum of the
 * legs, and the output ``fuel_sol`` is its value per block.
 *
 * Multi-fuel units: with a ``Generator.fuel_schedule`` the link draws
 * only in the blocks whose declared carrier is the link's; the output
 * ``fuel_active_sol`` (and PAMPL param ``fuel_active``) is 1 there and 0
 * elsewhere.  The link ``fuel`` names a ``Fuel`` whose emission factors
 * apply to the draw (``emission_legs_at``, read by ``EmissionSourceLP``).
 *
 * Out of service: when the link or its node is inactive in a stage
 * where the link is the unit's fuel (no ``fuel_schedule``, or the
 * declared carrier is the link's), the unit has no fuel there and is
 * pinned to zero (``pin_unfuelled_generator``) — unless it draws gas
 * through an active ``LngTerminal`` / ``GasTurbine`` in that stage.
 * An inactive ``LngTerminal`` pins the units it feeds by the same rule.
 *
 * @tparam Link     data struct (``DieselGeneratorLink``)
 * @tparam NodeLP   node LP of the link's carrier (``DieselNodeLP``)
 * @tparam NodeRef  pointer to the ``SingleId`` node member
 */

#pragma once

#include <cstddef>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/carrier.hpp>
#include <gtopt/fuel.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;
struct Generator;

/// One fuel-draw leg of a generator link: ``coef · col`` units of fuel
/// per hour, emitting ``factors`` [t / fuel unit] (nullptr = none).
/// The factor of a pollutant is resolved per pollutant: from ``factors``
/// when it lists the pollutant, else from ``fallback`` (a coal grade's
/// own table first, then the link's ``fuel``: a grade that declares only
/// SO₂ still burns the CO₂ of the link's fuel).
struct FuelDrawLeg
{
  ColIndex col {};
  double coef {0.0};
  const Array<FuelEmissionFactor>* factors {nullptr};
  const Array<FuelEmissionFactor>* fallback {nullptr};
};

/// Carrier declared in use by @p gen at block position @p block_pos of
/// @p stage (``Generator.fuel_schedule``); nullopt = no schedule (every
/// link of the unit draws).  Unknown stage / block uids or carrier
/// names in the schedule are validation errors and are ignored here.
[[nodiscard]] std::optional<Carrier> scheduled_fuel(const SystemContext& sc,
                                                    const Generator& gen,
                                                    const StageLP& stage,
                                                    std::size_t block_pos);

/// Per block position of @p stage: whether @p carrier is the fuel in use
/// there — ``scheduled_fuel(sc, gen, stage, b) == carrier`` for every
/// block position ``b``, with the schedule resolved once; all true when
/// @p gen has no ``fuel_schedule`` (every link of the unit draws).
[[nodiscard]] std::vector<bool> fuel_in_use_mask(const SystemContext& sc,
                                                 const Generator& gen,
                                                 const StageLP& stage,
                                                 Carrier carrier);

class GeneratorLP;

/// True when @p gen draws gas in @p stage through an active
/// ``LngTerminal`` link or ``GasTurbine`` (those ignore
/// ``fuel_schedule``).  A carrier link that is out of service there
/// then leaves the unit to that draw instead of pinning it.
[[nodiscard]] bool generator_has_gas_draw(const SystemContext& sc,
                                          const GeneratorLP& gen,
                                          const StageLP& stage);

/// Per block position of @p stage: whether an in-service carrier link
/// (diesel, fuel oil, firewood or coal; link and node active) fuels
/// @p gen there, i.e. its carrier is the fuel in use
/// (``fuel_in_use_mask``).
[[nodiscard]] std::vector<bool> carrier_link_fed_mask(const SystemContext& sc,
                                                      const GeneratorLP& gen,
                                                      const StageLP& stage);

/// A unit whose fuel link (or the link's node) is out of service in
/// @p stage has no fuel: in every block position @p bpos with
/// ``pin_at[bpos]`` this adds the row
///
///   P + Σ burn-leg columns + Σ commitment status u ≤ 0
///
/// (``<class_name>.nofuel``), so the unit neither generates nor commits
/// there instead of burning fuel that is never drawn (free fuel).
/// Returns the number of rows added.
std::size_t pin_unfuelled_generator(const SystemContext& sc,
                                    const GeneratorLP& gen,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    LinearProblem& lp,
                                    std::string_view class_name,
                                    Uid link_uid,
                                    const std::vector<bool>& pin_at);

class CommitmentLP;
struct LpFailure;

/// The no-load fuel commitment of @p gen when a link without its own
/// heat rate draws along the generator's fuel curve (nullptr when the
/// link sets ``heat_rate``: the curve is not read).
[[nodiscard]] const CommitmentLP* link_noload_commitment(
    const SystemContext& sc, const GeneratorLP& gen, const OptReal& link_hr);

/// Whether a generator link can price the burn of @p gen: the link sets
/// ``heat_rate``, or the unit has its own fuel curve (``heat_rate``,
/// ``heat_rate_segments`` or a committed ``noload_fuel``).
[[nodiscard]] bool link_has_fuel_curve(const GeneratorLP& gen,
                                       const OptReal& link_hr,
                                       const CommitmentLP* noload_cmt);

/// The `fail_lp` payload of a link for which `link_has_fuel_curve` is
/// false.
[[nodiscard]] LpFailure link_no_fuel_curve_failure(const GeneratorLP& gen);

/// Burn legs `(col, coef)` of @p gen in block @p buid drawn through a
/// link: ``heat_rate · P`` when the link sets @p link_hr, else the
/// generator's own fuel curve (`generator_fuel_burn_legs`).
/// @p gen_cols: `gen.lookup_generation_cols(scenario, stage)`.
[[nodiscard]] std::vector<std::pair<ColIndex, double>> link_fuel_burn_legs(
    const GeneratorLP& gen,
    const BIndexHolder<ColIndex>& gen_cols,
    const OptReal& link_hr,
    const CommitmentLP* noload_cmt,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid);

/// Heat rate [fuel unit / MWh] at which the SRMC of @p gen burns, drawn
/// through a link: @p link_hr when set, else the generator's cheapest
/// segment (``heat_rate_segments``) or scalar ``heat_rate`` (0 = none).
[[nodiscard]] double link_srmc_heat_rate(const GeneratorLP& gen,
                                         const OptReal& link_hr,
                                         StageUid suid,
                                         BlockUid buid);

/// Expected up-reserve deployment burn of @p gen in block @p buid:
/// ``(r_up, γ · heat_rate)`` per up provision of @p gen whose activation
/// energy is priced at the SRMC (`ReserveProvisionLP::
/// up_srmc_activation_factor`).  The SRMC of a carrier-fuelled unit
/// holds no fuel (the fuel is priced in the carrier network), so the
/// link draws this fuel from its node like the energy's own burn, and
/// the deployed energy pays the node's fuel price (#1214).  Empty when
/// @p heat_rate is not finite and > 0.
[[nodiscard]] std::vector<std::pair<ColIndex, double>>
reserve_activation_burn_legs(const SystemContext& sc,
                             const GeneratorLP& gen,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             BlockUid buid,
                             double heat_rate);

/// Constraint name of the rows of ``pin_unfuelled_generator``.
inline constexpr std::string_view NoFuelName {"nofuel"};

/// Fuel-in-use flags of a link per (stage, block) — the PAMPL param
/// ``fuel_active``.
using FuelActiveMap = gtopt::flat_map<std::tuple<StageUid, BlockUid>, double>;

template<typename Link, typename NodeLP, auto NodeRef>
class CarrierGeneratorLinkLP : public ObjectLP<Link>
{
public:
  using Base = ObjectLP<Link>;
  using typename Base::Element;

  static constexpr std::string_view FuelName {"fuel"};
  static constexpr std::string_view FuelActiveName {"fuel_active"};
  static constexpr std::string_view TypeKey {"type"};

  explicit CarrierGeneratorLinkLP(const Link& link, const InputContext& ic);

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Burn legs `(col, coef)` per block of a cell [fuel unit/h per unit
  /// of column]; empty when not built.
  [[nodiscard]] const auto& fuel_legs_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return find_or_empty_inner(fuel_legs_, scenario, stage);
  }

  /// Draw legs with their emission factors, per block of a cell.
  [[nodiscard]] const auto& emission_legs_at(const ScenarioLP& scenario,
                                             const StageLP& stage) const
  {
    return find_or_empty_inner(emission_legs_, scenario, stage);
  }

  [[nodiscard]] auto param_heat_rate() const noexcept
  {
    return this->object().heat_rate;
  }

  /// 1 where the link is the declared fuel, 0 where another link is;
  /// unset when the unit has no ``fuel_schedule`` or the cell is not
  /// built.
  [[nodiscard]] std::optional<double> param_fuel_active(StageUid s,
                                                        BlockUid b) const
  {
    if (const auto it = fuel_active_param_.find({s, b});
        it != fuel_active_param_.end())
    {
      return it->second;
    }
    return std::nullopt;
  }

private:
  STBIndexHolder<std::vector<std::pair<ColIndex, double>>> fuel_legs_;
  STBIndexHolder<std::vector<FuelDrawLeg>> emission_legs_;
  STBIndexHolder<double> fuel_active_;
  FuelActiveMap fuel_active_param_;
  bool pin_warned_ {false};
};

}  // namespace gtopt
