/**
 * @file      emission_source_lp.cpp
 * @brief     Substitute-out wiring for `EmissionSource` — every per-MWh
 *            emission contribution is stamped directly onto the
 *            generator dispatch column.
 * @date      2026-05-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * For each (scenario, stage, block), the per-source contribution to
 * its zone is the scalar
 *
 *   α_{s,b}  =  weight_z,p · (1 − capture_s,p) · (rate_s + upstream_s) · dur_b
 *              [tCO₂-eq per MW of dispatch]
 *
 * which is wired in three places, each only when active:
 *
 *   * cap row (if `EmissionZone.cap` set):
 *         cap_row[gen_col] += α_{s,b}
 *   * cumulative-emissions row (if `EmissionZone.cap_window` set)
 *     instead of the cap row:
 *         cum_row[gen_col] −= α_{s,b}
 *   * carbon tax (if `EmissionZone.price` set OR
 *     `objective_mode = "emissions"`):
 *         gen_col.cost += block_ecost(price · α_rate)
 *     (in the emissions objective `price` is the zone weight
 *     `emission_objective_weight`)
 *     (where `α_rate = α / dur` is the dur-free $/MWh form; block_ecost
 *     adds the per-block duration · probability · discount factors.)
 *   * allowance-pool drawdown (if `EmissionZone.allowance_pool` set):
 *         pool.energy_row_{b}[gen_col] += α_{s,b}
 *   * CCS opex (always, when `Generator.emission_captures[]` carries
 *     a row for this pollutant with non-zero `cost`):
 *         gen_col.cost += block_ecost(capture · effective_rate · capture_cost)
 *
 * Mirrors the existing CCS pattern (see the `lp.col_at(gcol).cost += ...`
 * adder below).  When the zone is *pure reporting* (no cap, no price,
 * no pool, not emissions-objective), nothing is wired into the LP and
 * only the per-block factor cache is populated — the cache feeds the
 * per-source output streams in `add_to_output`.
 */

#include <algorithm>
#include <format>
#include <optional>
#include <utility>
#include <vector>

#include <gtopt/active_ref.hpp>
#include <gtopt/allowance_pool_lp.hpp>
#include <gtopt/coal_generator_link_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/diesel_generator_link_lp.hpp>
#include <gtopt/emission_lp.hpp>
#include <gtopt/emission_source_lp.hpp>
#include <gtopt/emission_zone_lp.hpp>
#include <gtopt/firewood_generator_link_lp.hpp>
#include <gtopt/fuel_oil_generator_link_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

namespace
{
/// Resolve an `OptTRealFieldSched` to a scalar.  Handles the scalar
/// and per-stage-vector cases (0 past the end of the vector).  A
/// FileSched needs the InputContext machinery, which is not threaded
/// through here for `Generator.emission_captures[].rate/cost`: it yields
/// `nullopt` and the caller rejects it (validate_planning rejects it up
/// front; a capture silently read as 0 would overstate the emissions).
[[nodiscard]] std::optional<double> resolve_stage_scalar(
    const OptTRealFieldSched& field, std::size_t stage_index) noexcept
{
  if (!field.has_value()) {
    return 0.0;
  }
  const auto& val = *field;
  if (const auto* r = std::get_if<Real>(&val)) {
    return *r;
  }
  if (const auto* vec = std::get_if<std::vector<Real>>(&val)) {
    return stage_index < vec->size() ? (*vec)[stage_index] : 0.0;
  }
  return std::nullopt;  // FileSched
}
}  // namespace

EmissionSourceLP::EmissionSourceLP(const EmissionSource& src,
                                   const InputContext& ic)
    : Base(src, ic, Element::class_name)
    , rate_(ic, Element::class_name, id(), std::move(object().rate))
    , upstream_rate_(
          ic, Element::class_name, id(), std::move(object().upstream_rate))
    , fuel_rate_(ic, Element::class_name, id(), std::move(object().fuel_rate))
    , upstream_fuel_rate_(
          ic, Element::class_name, id(), std::move(object().upstream_fuel_rate))
{
}

bool EmissionSourceLP::add_to_lp(const SystemContext& sc,
                                 const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 LinearProblem& lp)
{
  if (!is_active(stage)) {
    return true;
  }

  const auto& src = emission_source();
  if (!src.generator.has_value()) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "generator",
                .value = "unset",
                .expected = "a generator reference",
            });
  }

  // Combustion (TTW) + optional upstream (WTT) rates [t/MWh].  Both
  // are counted toward the zone's α; reporting can split them post-
  // solve when needed.
  const auto rate = param_rate(stage.uid()).value_or(0.0);
  const auto upstream = param_upstream_rate(stage.uid()).value_or(0.0);
  // Fuel-basis factors [t / fuel-unit], applied to the generator's fuel
  // burn legs (exact for per-block and piecewise heat rates).
  const auto fuel_rate = param_fuel_rate(stage.uid()).value_or(0.0);
  const auto upstream_fuel =
      param_upstream_fuel_rate(stage.uid()).value_or(0.0);
  // Generator-link basis: the legs are the link's fuel draw, each with
  // the factors of its fuel / grade (resolved per block below).
  const bool link_basis = src.diesel_generator_link.has_value()
      || src.fuel_oil_generator_link.has_value()
      || src.coal_generator_link.has_value()
      || src.firewood_generator_link.has_value();
  if (!link_basis && rate + upstream == 0.0 && fuel_rate + upstream_fuel == 0.0)
  {
    return true;
  }

  auto&& zone = sc.element<EmissionZoneLP>(EmissionZoneLPSId {src.zone});
  if (!zone.is_active(stage)) {
    return true;
  }

  // Look up the GWP weight for THIS pollutant in the zone's
  // `emissions[]` table.  Sources whose pollutant isn't in the
  // zone's list contribute nothing (programming error or
  // out-of-scope pollutant — log and skip).  Weight defaults to 1.0
  // when the zone-factor row has no explicit `weight` (single-
  // pollutant zone, or CO₂-only basket).
  //
  // Pollutant references are matched name-or-uid (resolved against the
  // Emission registry): the zone may list `"co2"` while the source
  // carries `Uid{1}` (e.g. a row synthesized by a legacy fold).
  const auto& emissions = sc.elements<EmissionLP>();
  const auto as_emission = [](const EmissionLP& e) -> const Emission&
  { return e.emission(); };
  const auto& zone_emissions = zone.emission_zone().emissions;
  const auto& src_emission = src.emission;
  double weight = 0.0;
  bool emission_in_zone = false;
  for (const auto& zef : zone_emissions) {
    if (same_emission(zef.emission, src_emission, emissions, as_emission)) {
      weight = zef.weight.value_or(1.0);
      emission_in_zone = true;
      break;
    }
  }
  if (!emission_in_zone) {
    warn_once_per_key(
        WarnKey {"EmissionSource:pollutant_not_in_zone", uid()},
        "EmissionSource uid={} targets zone uid={} but the zone does not "
        "list pollutant — skipping.  Logged once per element.",
        uid(),
        zone.uid());
    return true;
  }

  auto&& gen = sc.element<GeneratorLP>(GeneratorLPSId {*src.generator});
  if (!gen.is_active(stage)) {
    return true;
  }

  // ── CCS / abatement: per-(generator, pollutant) capture row ────────
  // If `Generator.emission_captures[]` contains a row for this
  // pollutant, scale the contribution by `(1 − capture_rate)` and add
  // a per-ton objective adder `capture_cost` on the captured tonnage.
  double capture_rate = 0.0;
  double capture_cost = 0.0;
  // Per-stage vectors are laid out over the GLOBAL (active) stage list,
  // like every other stage schedule (`uididx_traits`).
  const auto stage_index = to_size(stage.stage_index());
  for (const auto& cap : gen.generator().emission_captures) {
    if (same_emission(cap.emission, src.emission, emissions, as_emission)) {
      const auto rate_v = resolve_stage_scalar(cap.rate, stage_index);
      const auto cost_v = resolve_stage_scalar(cap.cost, stage_index);
      if (!rate_v || !cost_v) {
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = !rate_v ? "emission_captures[].rate"
                                     : "emission_captures[].cost",
                    .value = "a file schedule",
                    .expected = "a scalar or a per-stage array",
                    .detail = std::format(
                        "generator '{}': file schedules are not supported "
                        "for emission captures",
                        gen.generator().name),
                });
      }
      capture_rate = *rate_v;
      capture_cost = *cost_v;
      break;
    }
  }
  const double net_factor = 1.0 - capture_rate;

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // Tolerant lookup: when every block of this (scenario, stage) was
  // skipped by the P1 zero-pmax optimization, ``generation_cols`` has
  // no outer key.  Use ``lookup_generation_cols`` (returns an empty
  // inner map) instead of the throwing ``generation_cols_at`` — the
  // per-block loop below then has nothing to do.  Symmetric to
  // ``WaterwayLP::flow_cols_at`` / ``lookup_flow_cols``.
  const auto& gen_cols = gen.lookup_generation_cols(scenario, stage);
  if (gen_cols.empty()) {
    return true;
  }

  // Wiring decisions for this (scenario, stage):
  //   * cap_row exists       ⇒ stamp `+α` per leg onto the leg column
  //   * effective_price > 0  ⇒ add `block_ecost(price · α_rate)` to the
  //                            leg column cost
  //   * pool_fk set          ⇒ stamp `+α` per leg onto pool.energy_row
  //   * cum_rows exist       ⇒ stamp `−α` per leg onto the zone's
  //                            cumulative-emissions StorageLP row of
  //                            the block (`cap_window`) — its cap row
  //                            then holds only the stage-end level.
  const auto find_row = [&](const STIndexHolder<RowIndex>& rows)
  {
    const auto it = rows.find(st_key);
    return it != rows.end() ? &it->second : nullptr;
  };
  const bool windowed = zone.has_cap_window();
  const RowIndex* cap_row_idx = windowed ? nullptr : find_row(zone.cap_rows());
  // `cap_window`: the zone's cumulative-emissions StorageLP rows (one
  // per block; balance time scale as for the allowance pool below).
  const STBIndexHolder<RowIndex>::mapped_type* cum_rows =
      windowed ? zone.find_energy_rows(scenario, stage) : nullptr;
  const double cum_ts =
      cum_rows != nullptr ? zone.balance_time_scale_at(scenario, stage) : 1.0;

  // Cost mode: the zone's absolute price (no tax when unset).  Emissions
  // objective: the zone weight relative to the reference zone
  // (1 when the zone has no price).
  const bool emissions_mode = sc.options().is_emissions_objective();
  const auto stage_price = zone.param_price(stage.uid());
  const double effective_price = emissions_mode
      ? emission_objective_weight(sc, zone, stage.uid())
      : stage_price.value_or(0.0);
  const bool has_tax = (effective_price != 0.0);

  const auto pool_fk = zone.emission_zone().allowance_pool;
  const STBIndexHolder<RowIndex>::mapped_type* pool_energy_rows = nullptr;
  double pool_ts = 1.0;
  if (pool_fk.has_value()) {
    // Tolerant reference (see active_ref.hpp): an inactive pool has no
    // energy row in this cell — the pool debit is omitted there.
    auto&& pool = sc.element<AllowancePoolLP>(AllowancePoolLPSId {*pool_fk});
    pool_energy_rows = pool.find_energy_rows(scenario, stage);
    pool_ts = pool.balance_time_scale_at(scenario, stage);
    if (pool_energy_rows == nullptr) {
      warn_ref_once(Element::class_name.full_name(),
                    uid(),
                    "allowance-pool debit",
                    pool.uid());
    }
  }

  const bool fuel_basis = (fuel_rate + upstream_fuel) != 0.0;

  // Link-basis draw legs of this (scenario, stage), per block.
  const BIndexHolder<std::vector<FuelDrawLeg>>* link_legs = nullptr;
  if (const auto& l = src.diesel_generator_link) {
    link_legs =
        &sc.element<DieselGeneratorLinkLP>(DieselGeneratorLinkLPSId {*l})
             .emission_legs_at(scenario, stage);
  } else if (const auto& f = src.fuel_oil_generator_link) {
    link_legs =
        &sc.element<FuelOilGeneratorLinkLP>(FuelOilGeneratorLinkLPSId {*f})
             .emission_legs_at(scenario, stage);
  } else if (const auto& c = src.coal_generator_link) {
    link_legs = &sc.element<CoalGeneratorLinkLP>(CoalGeneratorLinkLPSId {*c})
                     .emission_legs_at(scenario, stage);
  } else if (const auto& w = src.firewood_generator_link) {
    link_legs =
        &sc.element<FirewoodGeneratorLinkLP>(FirewoodGeneratorLinkLPSId {*w})
             .emission_legs_at(scenario, stage);
  }
  // Factor of this source's pollutant on a draw leg [t per fuel unit]:
  // (combustion, upstream), from the leg's own table (a coal grade) when
  // it lists the pollutant, else from its fallback (the link's `fuel`).
  // Resolved per pollutant: a grade with only SO₂ must not zero the CO₂
  // of the link fuel, and a CH₄ upstream factor on the link still
  // applies beside a grade's CO₂.
  const auto find_factor = [&](const Array<FuelEmissionFactor>* factors)
      -> std::optional<std::pair<double, double>>
  {
    if (factors == nullptr) {
      return std::nullopt;
    }
    for (const auto& fef : *factors) {
      if (same_emission(fef.emission, src_emission, emissions, as_emission)) {
        return std::pair {
            resolve_stage_scalar(fef.combustion, stage_index).value_or(0.0),
            resolve_stage_scalar(fef.upstream, stage_index).value_or(0.0)};
      }
    }
    return std::nullopt;
  };
  const auto factor_of =
      [&](const FuelDrawLeg& leg) -> std::pair<double, double>
  {
    if (const auto f = find_factor(leg.factors)) {
      return *f;
    }
    return find_factor(leg.fallback).value_or(std::pair {0.0, 0.0});
  };
  // No-load fuel (`Commitment.noload_fuel · u`) joins the fuel-basis
  // legs; CommitmentLP is built before EmissionSourceLP.
  const CommitmentLP* noload_cmt =
      fuel_basis ? find_noload_fuel_commitment(sc, gen) : nullptr;

  // Per-block output-reconstruction caches (populated below; consumed
  // by add_to_output).  Populated regardless of whether any LP wiring
  // fires, so reporting-only zones still emit the full streams.
  BIndexHolder<BlockEmission> blk_emissions;
  BIndexHolder<double> blk_rate_value;
  BIndexHolder<double> blk_upstream_rate_value;
  BIndexHolder<double> blk_fuel_rate_value;
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> blk_weighted_emit;
  map_reserve_all(
      gen_cols.size(), blk_emissions, blk_rate_value, blk_weighted_emit);
  if (upstream != 0.0) {
    map_reserve(blk_upstream_rate_value, gen_cols.size());
  }
  if (fuel_basis) {
    map_reserve(blk_fuel_rate_value, gen_cols.size());
  }

  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto gcol_it = gen_cols.find(buid);
    if (gcol_it == gen_cols.end()) {
      continue;
    }
    const auto dur = block.duration();
    const auto gcol = gcol_it->second;

    // Per-MW-of-column rates [t / MWh-of-column]: generation basis on
    // the dispatch column, fuel basis on every fuel-burn leg (the
    // dispatch column itself and, for piecewise heat rates, the
    // heat-rate slack columns).  Legs on the same column are merged.
    BlockEmission rates;
    const auto add_rate = [&](ColIndex col, double comb, double upstr)
    {
      if (comb == 0.0 && upstr == 0.0) {
        return;
      }
      const auto it = std::ranges::find(rates, col, &EmissionLeg::col);
      if (it != rates.end()) {
        it->combustion += comb;
        it->upstream += upstr;
      } else {
        rates.push_back({
            .col = col,
            .combustion = comb,
            .upstream = upstr,
            .captured = 0.0,
        });
      }
    };
    add_rate(gcol, rate, upstream);
    if (fuel_basis) {
      for (const auto& [col, burn] :
           generator_fuel_burn_legs(gen, noload_cmt, scenario, stage, buid))
      {
        add_rate(col, fuel_rate * burn, upstream_fuel * burn);
      }
    }
    if (link_legs != nullptr) {
      if (const auto it = link_legs->find(buid); it != link_legs->end()) {
        for (const auto& leg : it->second) {
          const auto [comb, upstr] = factor_of(leg);
          add_rate(leg.col, comb * leg.coef, upstr * leg.coef);
        }
      }
    }
    if (rates.empty()) {
      continue;
    }

    BlockEmission blk;
    blk.reserve(rates.size());
    auto& weighted = blk_weighted_emit[buid];
    for (const auto& [col, comb, upstr, unused] : rates) {
      const double leg_rate = comb + upstr;  // gross t / MWh-of-column
      // α_rate [tCO₂-eq / MWh-of-column], dur-free; α = α_rate · dur.
      const double alpha_rate = weight * net_factor * leg_rate;
      const double alpha_block = alpha_rate * dur;

      // ── Cap row coefficient (only when zone has a cap row at (s,t))
      // Multiple sources may target the same (zone, column) pair (e.g.
      // two pollutants in a basket): read-modify-write to accumulate.
      if (cap_row_idx != nullptr) {
        const auto existing = lp.get_coeff(*cap_row_idx, col);
        lp.set_coeff(*cap_row_idx, col, existing + alpha_block);
      }
      if (cum_rows != nullptr) {
        if (const auto it = cum_rows->find(buid); it != cum_rows->end()) {
          const auto existing = lp.get_coeff(it->second, col);
          lp.set_coeff(it->second, col, existing - (alpha_block * cum_ts));
        }
      }

      // ── Carbon tax (price or emissions_mode) ──────────────────────
      if (has_tax) {
        lp.col_at(col).cost += CostHelper::block_ecost(
            scenario, stage, block, effective_price * alpha_rate);
      }

      // ── Allowance-pool drawdown ───────────────────────────────────
      if (pool_energy_rows != nullptr) {
        const auto it = pool_energy_rows->find(buid);
        if (it != pool_energy_rows->end()) {
          const auto existing = lp.get_coeff(it->second, col);
          lp.set_coeff(it->second, col, existing + (alpha_block * pool_ts));
        }
      }

      // ── CCS opex: capture_cost per captured ton ───────────────────
      if (capture_rate > 0.0 && capture_cost > 0.0) {
        lp.col_at(col).cost += CostHelper::block_ecost(
            scenario, stage, block, capture_rate * leg_rate * capture_cost);
      }

      // ── Reporting legs (net of capture, per block) ────────────────
      blk.push_back({
          .col = col,
          .combustion = net_factor * comb * dur,
          .upstream = net_factor * upstr * dur,
          .captured = capture_rate * leg_rate * dur,
      });
      weighted.emplace_back(col, net_factor * leg_rate * dur);
    }

    blk_emissions[buid] = std::move(blk);
    blk_rate_value[buid] = rate;
    if (upstream != 0.0) {
      blk_upstream_rate_value[buid] = upstream;
    }
    if (fuel_basis) {
      blk_fuel_rate_value[buid] = fuel_rate;
    }
  }

  if (!blk_emissions.empty()) {
    // ── PAMPL `emission_source("X").emissions` registration ────────
    // Expose the per-block NET (post-capture) emission expression
    // `Σ_legs coef_b · col_b` to user constraints via the AMPL
    // `block_cols_weighted_sum` registry.  UCs can express "emissions
    // of source X over the stage" as
    // `sum(b in blocks) emission_source("X").emissions`.
    static constexpr auto ampl_name = Element::class_name.snake_case();
    sc.add_ampl_variable(
        ampl_name, uid(), EmissionsName, scenario, stage, blk_weighted_emit);

    block_emissions_[st_key] = std::move(blk_emissions);
    rate_values_[st_key] = std::move(blk_rate_value);
    if (!blk_upstream_rate_value.empty()) {
      upstream_rate_values_[st_key] = std::move(blk_upstream_rate_value);
    }
    if (!blk_fuel_rate_value.empty()) {
      fuel_rate_values_[st_key] = std::move(blk_fuel_rate_value);
    }
  }

  return true;
}

bool EmissionSourceLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  // Reconstruct each per-source stream from
  //   value_{s,t,b} = primal(gen_col_{s,t,b}) · factor_{s,t,b}
  // and emit via the value-emit OutputContext path (no LP-scale
  // unwrap — values are physical tons per block).
  STBIndexHolder<double> emissions_values;
  STBIndexHolder<double> combustion_values;
  STBIndexHolder<double> upstream_values;
  STBIndexHolder<double> captured_values;

  map_reserve_all(block_emissions_.size(),
                  emissions_values,
                  combustion_values,
                  upstream_values,
                  captured_values);

  bool any_upstream = false;
  bool any_captured = false;

  for (const auto& [st_key, blocks] : block_emissions_) {
    auto& emissions_st = emissions_values[st_key];
    auto& combustion_st = combustion_values[st_key];
    auto& upstream_st = upstream_values[st_key];
    auto& captured_st = captured_values[st_key];
    map_reserve_all(
        blocks.size(), emissions_st, combustion_st, upstream_st, captured_st);

    for (const auto& [buid, blk] : blocks) {
      double comb = 0.0;
      double upstr = 0.0;
      double capt = 0.0;
      for (const auto& leg : blk) {
        const auto sol = out.primal(leg.col);
        comb += leg.combustion * sol;
        upstr += leg.upstream * sol;
        capt += leg.captured * sol;
        any_upstream = any_upstream || leg.upstream != 0.0;
        any_captured = any_captured || leg.captured != 0.0;
      }

      combustion_st[buid] = comb;
      upstream_st[buid] = upstr;
      captured_st[buid] = capt;
      emissions_st[buid] = comb + upstr;
    }
  }

  out.add_col_sol_values(cname, EmissionsName, pid, emissions_values);
  out.add_col_sol_values(cname, CombustionName, pid, combustion_values);
  if (any_upstream) {
    out.add_col_sol_values(cname, UpstreamName, pid, upstream_values);
  }
  if (any_captured) {
    out.add_col_sol_values(cname, CapturedName, pid, captured_values);
  }

  // Per-MWh rate streams (raw input coefficient broadcast across blocks).
  if (!rate_values_.empty()) {
    out.add_col_sol_values(cname, RateName, pid, rate_values_);
  }
  if (!upstream_rate_values_.empty()) {
    out.add_col_sol_values(cname, UpstreamRateName, pid, upstream_rate_values_);
  }
  if (!fuel_rate_values_.empty()) {
    out.add_col_sol_values(cname, FuelRateName, pid, fuel_rate_values_);
  }

  return true;
}

}  // namespace gtopt
