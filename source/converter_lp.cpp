/**
 * @file      converter_lp.cpp
 * @brief     Implementation of converter LP formulation
 * @date      Wed Apr  2 02:12:47 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements ConverterLP construction and add_to_lp, which
 * builds LP variables and constraints for energy conversion rate coupling.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <format>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/battery_lp.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/converter_lp.hpp>
#include <gtopt/coupler_fail_closed.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

ConverterLP::ConverterLP(const Converter& pconverter, InputContext& ic)
    : CapacityBase(pconverter, ic, Element::class_name)
    , conversion_rate(
          ic, Element::class_name, id(), std::move(converter().conversion_rate))
{
}

bool ConverterLP::add_to_lp(SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) [[unlikely]]
  {
    return false;
  }

  // Tolerant element lookups: for expansion batteries with pmax=0
  // (active only in future stages), the synthetic generator, demand,
  // or battery LP elements may be absent or have no columns for this
  // (scenario, stage).  Skip the converter entirely in that case —
  // there is nothing to couple.
  const GeneratorLP* gen_ptr = nullptr;
  const DemandLP* dem_ptr = nullptr;
  const BatteryLP* bat_ptr = nullptr;
  try {
    gen_ptr = &sc.element<GeneratorLP>(generator_sid());
    dem_ptr = &sc.element<DemandLP>(demand_sid());
    bat_ptr = &sc.element<BatteryLP>(battery_sid());
  } catch (const std::exception&) {
    return true;  // element not in LP — skip silently
  }

  // Fail-closed coupler (R2): the discharge generator and the battery
  // flows exist only through this converter.  When the converter is
  // inactive, or the battery is not in service, the coupling rows cannot
  // be written — close the producing columns (discharge generation and
  // both battery flows) instead of leaving them free (energy from
  // nowhere).  The charge demand keeps its upper bound (it is a consumer
  // like any other) but loses its floor: with no battery behind it a
  // `pmin_charge` floor would force energy from the bus into nothing.
  if (!is_active(stage) || !bat_ptr->is_active(stage)) [[unlikely]] {
    close_producing_cols(lp, gen_ptr->lookup_generation_cols(scenario, stage));
    for (const auto& [buid, lcol] : dem_ptr->lookup_load_cols(scenario, stage))
    {
      auto& col = lp.col_at(lcol);
      col.lowb = std::min(col.lowb, 0.0);
    }
    close_producing_cols(lp, bat_ptr->finp_cols_at(scenario, stage));
    close_producing_cols(lp, bat_ptr->fout_cols_at(scenario, stage));
    return true;
  }

  const auto [opt_capacity, capacity_col] = capacity_and_col(stage, lp);

  const auto stage_conversion_rate =
      conversion_rate.at(stage.uid()).value_or(1.0);

  auto&& blocks = stage.blocks();

  auto&& gen_cols = gen_ptr->lookup_generation_cols(scenario, stage);
  // Tolerant lookup: a battery with pmax_charge = 0 in every block of the
  // stage has no load columns at all (P1 zero-lmax skip).
  auto&& demand_cols = dem_ptr->lookup_load_cols(scenario, stage);
  if (dem_ptr->has_fail_segments()) {
    throw std::runtime_error(std::format(
        "Converter uid={}: demand uid={} uses a stepwise failure curve "
        "(fail_segments); a converter charge demand must be a single "
        "load column (set its fcost)",
        uid(),
        dem_ptr->uid()));
  }
  // Lossless mode: one signed flow per block instead of the pair.  A
  // battery that charges on one bus and discharges on another (a user
  // converter, `source_generator`) keeps two columns: they are two
  // different exchanges, and at 100 % they burn nothing.
  const bool signed_flow = sc.options().lossless()
      && stage_conversion_rate > 0.0 && same_bus(sc, *gen_ptr, *dem_ptr);

  auto&& finp_cols = bat_ptr->finp_cols_at(scenario, stage);
  auto&& fout_cols = bat_ptr->fout_cols_at(scenario, stage);

  // Power axis not built yet: a converter marked for expansion
  // (`power_expcap`·`power_expmod` > 0 in some stage) has no capacity
  // column in a stage before its first expansion stage, and its rating
  // there is the existing `power_capacity` (0 when unset, as
  // `capacity_and_col` reports).  The synthetic discharge generator and
  // charge demand are rated at the largest per-stage power bound
  // (`power_capmax`), so without this the unbuilt candidate charged and
  // discharged at full power, burning energy for free through
  // simultaneous operation.  Same capacity row as an expansion stage,
  // with the constant rating in place of the column: p_charge +
  // p_discharge ≤ C; with C = 0 both columns are closed instead (no
  // row).  A converter that is not marked for expansion keeps its
  // historical form (its rating lives in the synthetic columns' bounds).
  const auto prebuild_capacity = [&] -> std::optional<double>
  {
    if (capacity_col || !expansion_marked() || !opt_capacity
        || *opt_capacity >= LinearProblem::DblMax / 2)
    {
      return std::nullopt;
    }
    return std::max(*opt_capacity, 0.0);
  }();
  if (prebuild_capacity && *prebuild_capacity <= 0.0) {
    const auto close_col = [&](ColIndex col)
    {
      auto& c = lp.col_at(col);
      c.uppb = 0.0;
      c.lowb = std::min(c.lowb, 0.0);
    };
    for (const auto& [buid, gcol] : gen_cols) {
      close_col(gcol);
    }
    for (const auto& [buid, dcol] : demand_cols) {
      close_col(dcol);
    }
    // A Commitment gating the closed discharge generator or charge demand
    // is off too (#1214): its status could stay pinned on
    // (`must_run`, `fixed_status = 1`), and p ≥ pmin·u against a column
    // closed at 0 made the stage infeasible.  CommitmentLP runs before
    // ConverterLP (system_lp.hpp), so its status columns exist here.
    const auto gen_index = sc.element_index(generator_sid());
    const auto dem_index = sc.element_index(demand_sid());
    for (const auto& cmt : sc.elements<CommitmentLP>()) {
      const bool gates = cmt.targets_generator()
          ? sc.element_index(cmt.generator_sid()) == gen_index
          : cmt.demand_index() == dem_index;
      if (!gates) {
        continue;
      }
      if (const auto* ucols = cmt.find_status_cols(scenario, stage);
          ucols != nullptr)
      {
        for (const auto& [buid, ucol] : *ucols) {
          auto& c = lp.col_at(ucol);
          c.lowb = 0.0;
          c.uppb = 0.0;
        }
      }
    }
  }
  // Rating as a constant row (only for an existing C > 0).
  const auto prebuild_row_capacity =
      prebuild_capacity.value_or(0.0) > 0.0 ? prebuild_capacity : std::nullopt;

  BIndexHolder<RowIndex> grows;
  BIndexHolder<RowIndex> drows;
  BIndexHolder<RowIndex> crows;
  map_reserve(grows, blocks.size());
  map_reserve(drows, blocks.size());
  map_reserve(crows, blocks.size());

  // Who owns the mode binaries (see "Conditional commitment" below).
  const auto legacy_commitment = converter().commitment.value_or(false);
  const CommitmentLP* charge_cmt = nullptr;
  {
    const auto dem_index = sc.element_index(demand_sid());
    for (const auto& cmt : sc.elements<CommitmentLP>()) {
      if (!cmt.targets_generator() && cmt.demand_index() == dem_index
          && cmt.find_status_cols(scenario, stage) != nullptr)
      {
        charge_cmt = &cmt;
        break;
      }
    }
  }
  // Status columns of the CommitmentLP on the discharge generator, paired
  // by resolved element index (uid and name references alike).
  const BIndexHolder<ColIndex>* shared_ucol = nullptr;
  if (legacy_commitment || charge_cmt != nullptr) {
    const auto gen_index = sc.element_index(generator_sid());
    for (const auto& cmt : sc.elements<CommitmentLP>()) {
      if (!cmt.targets_generator()
          || sc.element_index(cmt.generator_sid()) != gen_index)
      {
        continue;
      }
      shared_ucol = cmt.find_status_cols(scenario, stage);
      if (shared_ucol != nullptr) {
        break;
      }
    }
  }

  for (const auto& block : blocks) {
    const auto buid = block.uid();

    // LP-size / robustness: when the synthetic discharge generator or
    // charge demand elided this block (gold-standard zero-envelope P1
    // skip), that direction has no rating: pin its battery-side flow to
    // 0, couple only the surviving direction, and skip the capacity /
    // envelope rows.  Write-out rule: an absent coupling row has a 0
    // dual (it never bound), the natural zero.
    const auto gcol_it = gen_cols.find(buid);
    const auto dcol_it = demand_cols.find(buid);
    const auto fout_it = fout_cols.find(buid);
    const auto finp_it = finp_cols.find(buid);
    if (gcol_it == gen_cols.end() || dcol_it == demand_cols.end()
        || fout_it == fout_cols.end() || finp_it == finp_cols.end())
    {
      // Pre-fix this `continue` left BOTH sides uncoupled, so when the
      // charge demand was elided (``pmax_charge`` = 0 in a block) the
      // battery ``finp`` column stayed in [0, +inf) with no row (free
      // charging, energy from nowhere) AND the discharge generator was
      // free generation at ``discharge_cost``.  Now: pin the battery-side
      // flow whose grid partner is missing to 0, and still couple the side
      // that has both columns.
      if (gcol_it == gen_cols.end() && fout_it != fout_cols.end()) {
        lp.col_at(fout_it->second).uppb = 0.0;
      }
      if (dcol_it == demand_cols.end() && finp_it != finp_cols.end()) {
        lp.col_at(finp_it->second).uppb = 0.0;
      }
      // Unbuilt power axis with an existing rating: the one surviving
      // direction is bounded by it alone.
      if (prebuild_row_capacity) {
        const auto cap_col = [&](ColIndex col)
        {
          auto& c = lp.col_at(col);
          c.uppb = std::min(c.uppb, *prebuild_row_capacity);
        };
        if (gcol_it != gen_cols.end()) {
          cap_col(gcol_it->second);
        }
        if (dcol_it != demand_cols.end()) {
          cap_col(dcol_it->second);
        }
      }
      const auto ctx =
          make_block_context(scenario.uid(), stage.uid(), block.uid());
      if (gcol_it != gen_cols.end() && fout_it != fout_cols.end()) {
        auto grow =
            SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = GenerationName,
                .variable_uid = uid(),
                .context = ctx,
            }
                .equal(0);
        grow[fout_it->second] = -stage_conversion_rate;
        grow[gcol_it->second] = +1;
        grows[buid] = lp.add_row(std::move(grow));
      }
      if (dcol_it != demand_cols.end() && finp_it != finp_cols.end()) {
        auto drow =
            SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = DemandName,
                .variable_uid = uid(),
                .context = ctx,
            }
                .equal(0);
        drow[finp_it->second] = -stage_conversion_rate;
        drow[dcol_it->second] = +1;
        drows[buid] = lp.add_row(std::move(drow));
      }
      continue;
    }

    const auto block_context =
        make_block_context(scenario.uid(), stage.uid(), block.uid());
    const auto gcol = gcol_it->second;
    {
      auto grow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = GenerationName,
              .variable_uid = uid(),
              .context = block_context,
          }
              .equal(0);
      const auto ocol = fout_it->second;

      grow[ocol] = -stage_conversion_rate;
      grow[gcol] = +1;
      grows[buid] = lp.add_row(std::move(grow));
    }

    // Lossless mode: discharge and charge are the two signs of one flow.
    // The generation column runs over [−Pc, Pd] (negative = charging), the
    // battery outflow follows it, and the charge columns are closed.  The
    // cycling costs move to |flow|.
    if (signed_flow) {
      // The cost of |flow| is an envelope z ≥ |p|: a negative one would
      // let z grow for free.
      if (const double cost = lp.col_at(gcol).cost; cost < 0.0) {
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = "discharge_cost",
                    .value = std::format("{} (objective units)", cost),
                    .expected = ">= 0 under model_options.lossless",
                    .block = buid,
                });
      }
      // With ``Converter.commitment`` a floor holds only while its mode is
      // on: take it off the bounds, then gate it with the mode binary.
      const auto take_floor = [&](bool gated, ColIndex col)
      {
        const double floor = gated ? std::max(lp.get_col_lowb(col), 0.0) : 0.0;
        if (floor > 0.0) {
          lp.col_at(col).lowb = 0.0;
        }
        return floor;
      };
      const double discharge_floor =
          take_floor(legacy_commitment && shared_ucol == nullptr, gcol);
      const double charge_floor = take_floor(
          legacy_commitment && charge_cmt == nullptr, dcol_it->second);
      add_signed_block(lp,
                       {
                           .generation = gcol,
                           .load = dcol_it->second,
                           .fout = fout_it->second,
                           .finp = finp_it->second,
                           .rate = stage_conversion_rate,
                           .capacity_col = capacity_col,
                           .capacity = prebuild_row_capacity,
                           .context = block_context,
                       },
                       crows);
      for (const auto& [floor, charging] :
           {
               std::pair {discharge_floor, false},
               std::pair {charge_floor, true},
           })
      {
        if (floor > 0.0) {
          add_signed_floor(sc,
                           scenario,
                           stage,
                           lp,
                           buid,
                           {
                               .flow = gcol,
                               .floor = floor,
                               .charging = charging,
                           });
        }
      }
      add_signed_flow_headroom(
          sc,
          scenario,
          stage,
          lp,
          *gen_ptr,
          *dem_ptr,
          {
              .flow = gcol,
              .closed = dcol_it->second,
              .capacity_col = capacity_col,
              .labels =
                  {
                      .class_name = Element::class_name.full_name(),
                      .uid = uid(),
                      .context = block_context,
                  },
          });
      continue;
    }

    const auto dcol = dcol_it->second;
    {
      const auto icol = finp_it->second;
      auto drow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = DemandName,
              .variable_uid = uid(),
              .context = block_context,
          }
              .equal(0);
      drow[icol] = -stage_conversion_rate;
      drow[dcol] = +1;
      drows[buid] = lp.add_row(std::move(drow));
    }

    // adding the capacity constraint
    if (capacity_col) {
      auto crow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = CapacityName,
              .variable_uid = uid(),
              .context = block_context,
          }
              .greater_equal(0);

      crow[*capacity_col] = 1;
      crow[gcol] = -1;
      crow[dcol] = -1;

      crows[buid] = lp.add_row(std::move(crow));
    } else if (prebuild_row_capacity) {
      // Unbuilt power axis: p_charge + p_discharge ≤ C (existing rating).
      auto crow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = CapacityName,
              .variable_uid = uid(),
              .context = block_context,
          }
              .greater_equal(-*prebuild_row_capacity);
      crow[gcol] = -1;
      crow[dcol] = -1;

      crows[buid] = lp.add_row(std::move(crow));
    }

    // Battery power envelope (valid inequality, default ON):
    //
    //   p_charge / Pc_max + p_discharge / Pd_max ≤ 1
    //
    // Pc_max / Pd_max are the HARD per-block bounds of the synthetic
    // charge demand / discharge generator columns, so the row never cuts
    // a schedule a real inverter can run (it shares one power rating
    // between both directions).  It removes the LP vertex where the
    // battery charges and discharges simultaneously at full power — the
    // cheapest way for a lossy (η < 1) battery to "burn" surplus energy.
    // Partial simultaneous operation inside the envelope (e.g. 50 %/50 %)
    // is still LP-feasible; only the mode binaries with the
    // charge/discharge exclusivity row (``commitment`` +
    // ``exclusive_charge_discharge``, default on) forbid it entirely.
    // The envelope is emitted for those too: it is redundant there but
    // still tightens a relaxed (continuous-phase) u.
    //
    // Expansion: the converter's expandable ``capacity`` already adds
    // ``p_charge + p_discharge ≤ capacity`` (the linear valid inequality
    // for a variable rating); the envelope uses the column bounds, which
    // are hard limits independent of that capacity, so both stay valid.
    //
    // Skipped when either bound is ≤ 0 (one direction off — no
    // simultaneity possible), unbounded (no finite rating to normalise
    // by), or when the hard floors (pmin_charge / pmin_discharge) already
    // force a point OUTSIDE the envelope (explicit user schedule that the
    // row would make infeasible).  Row scaled by max(Pc, Pd) → coefficients ≥
    // 1, RHS in MW.
    if (sc.options().battery_power_envelope()) {
      const double pd_max = lp.get_col_uppb(gcol);
      const double pc_max = lp.get_col_uppb(dcol);
      // ≥ 1e20 MW = "no rating" sentinel (DblMax or solver infinity).
      static constexpr double unbounded_mw = 1e20;
      const bool finite = pd_max < unbounded_mw && pc_max < unbounded_mw;
      // A hard floor schedule outside the envelope (e.g. pinned
      // pmin_charge = pmin_discharge = full power) would turn the row
      // into an infeasibility — respect the user's explicit schedule.
      const bool forced_outside = finite && pd_max > 0.0 && pc_max > 0.0
          && ((lp.get_col_lowb(gcol) / pd_max)
                  + (lp.get_col_lowb(dcol) / pc_max)
              > 1.0 + 1e-9);
      if (pd_max > 0.0 && pc_max > 0.0 && finite && !forced_outside) {
        const double pref = std::max(pc_max, pd_max);
        auto erow =
            SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = PowerEnvelopeName,
                .variable_uid = uid(),
                .context = block_context,
            }
                .less_equal(pref);
        erow[gcol] = pref / pd_max;
        erow[dcol] = pref / pc_max;
        power_envelope_rows[std::tuple {scenario.uid(), stage.uid()}][buid] =
            lp.add_row(std::move(erow));
      }
    }
  }

  // Native BESS reserve deliverability rows (opt-in via
  // ``Battery.reserve_sustain_hours``).  ReserveProvisionLP ran earlier
  // and skipped its generic generator rows for this battery.
  if (bat_ptr->battery().reserve_sustain_hours.has_value()) {
    add_native_reserve_rows(
        sc, scenario, stage, lp, *gen_ptr, *dem_ptr, *bat_ptr);
  }

  // Fixed storage duration: installed energy = ratio × installed power.
  // Couples the battery's energy-axis expansion (BatteryLP capainst) with
  // this converter's power-axis expansion, so a candidate is built as one
  // technology (e.g. a 4 h battery).  Needs both capacity columns; when
  // only one axis has a column (fixed energy or fixed power) the ratio is
  // a property of the inputs and nothing is added.  Both capacity columns
  // are stage-level (built once per scene, on its first scenario), so the
  // row is emitted once per stage too: one copy per scenario would only
  // add identical, linearly dependent rows.
  if (const auto ratio = converter().energy_power_ratio;
      ratio && *ratio > 0 && scenario.is_first())
  {
    const auto bat_cap_col = bat_ptr->capacity_col_at(stage);
    if (bat_cap_col && capacity_col) {
      auto row =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = DurationName,
              .variable_uid = uid(),
              .context = make_stage_context(scenario.uid(), stage.uid()),
          }
              .equal(0);
      row[*bat_cap_col] = 1.0;
      row[*capacity_col] = -*ratio;
      std::ignore = lp.add_row(std::move(row));
    }
  }

  // Conditional commitment: when ``Converter.commitment`` is set,
  // gate the synthetic charge ``Demand`` and discharge ``Generator``
  // bounds with per-block binaries.  Mirrors PLEXOS
  // ``Battery.Commitment Status``.
  //
  // Discharge side: when the generator has a CommitmentLP (true for a
  // battery with ``Battery.commitment`` or a charge-mode Commitment, via
  // ``System::expand_batteries()`` synthesis, or an explicit
  // discharge-mode Commitment), its
  // ``u_commit`` status IS the discharge-mode binary and the gating
  // ``gen ≤ pmax × u`` / ``gen ≥ Commitment.pmin × u`` is already
  // emitted by ``CommitmentLP::add_to_lp`` — nothing to add here.
  // Fallback (legacy, user-built converters without a Commitment):
  // a local ``u_discharge`` binary gating the ``Generator.pmin`` /
  // ``pmax`` col bounds.
  //
  // Charge side: always its OWN ``u_charge`` mode binary.  It must not
  // reuse the discharge ``u_commit``: with one shared u, a committed
  // block would have to honour ``load ≥ pmin_charge`` AND ``gen ≥
  // pmin_discharge`` at once — charge and discharge simultaneously or
  // idle — and a discharge floor above the discharge rating (u ≡ 0)
  // would also lock out charging.  PLEXOS Min Charge / Min Discharge
  // Level and UC.jl min charge / discharge rates are per-mode floors.
  //
  // Charge/discharge exclusivity constraint (default on,
  // ``Converter.exclusive_charge_discharge``): ``u_charge + u_discharge
  // ≤ 1`` per block on the two mode binaries, so the battery is never
  // in both modes in the same block.
  //
  // Uniform commitment: a charge-mode Commitment (a
  // CommitmentLP gating this converter's charge Demand) owns the charge
  // binary and its rows; this converter then adds only the exclusivity
  // row on the two Commitment statuses.
  // One signed flow is exclusive by itself: its only mode binaries are the
  // ones that gate a floor (`add_signed_floor`).
  if (!signed_flow && (legacy_commitment || charge_cmt != nullptr)) {
    const bool exclusive =
        converter().exclusive_charge_discharge.value_or(true);
    // Same LP-relaxation rule as CommitmentLP for a continuous phase.
    const auto mode_domain = sc.simulation().phase_is_continuous(stage)
        ? IntegerDomain::Relaxed
        : IntegerDomain::Binary;

    for (const auto& block : blocks) {
      const auto buid = block.uid();
      const auto block_ctx =
          make_block_context(scenario.uid(), stage.uid(), buid);
      const auto gcol_it = gen_cols.find(buid);
      const auto dcol_it = demand_cols.find(buid);
      if (gcol_it == gen_cols.end() || dcol_it == demand_cols.end()) {
        continue;
      }
      const auto gcol = gcol_it->second;
      const auto dcol = dcol_it->second;
      const auto block_pmin = lp.get_col_lowb(gcol);
      const auto block_pmax = lp.get_col_uppb(gcol);
      const auto block_lmin = lp.get_col_lowb(dcol);
      const auto block_lmax = lp.get_col_uppb(dcol);
      // The mode rows ``p − P̄·u ≤ 0`` take the column bound as big-M:
      // an unbounded side (DblMax / solver-infinity sentinel) must not
      // reach a matrix coefficient.
      const auto require_finite_mode_bound =
          [&](double bound, std::string_view field, std::string_view side)
      {
        const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);
        if (std::isfinite(bound) && !is_infinity(bound, inf_lim)) [[likely]] {
          return;
        }
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = field,
                    .value = "unbounded",
                    .expected = "a finite rating of the gated side",
                    .detail = std::format(
                        "the {} mode binary of block {} gates a column "
                        "with no finite upper bound (big-M of the mode "
                        "row); set the battery's {} or the {}'s bound",
                        side,
                        buid,
                        field == "pmax" ? "pmax_discharge" : "pmax_charge",
                        side == "discharge" ? "generator" : "demand"),
                    .block = buid,
                });
      };
      // Discharge / charge mode binaries of this block (when present).
      std::optional<ColIndex> u_dis_col;
      std::optional<ColIndex> u_chg_col;
      if (shared_ucol != nullptr) {
        if (const auto it = shared_ucol->find(buid); it != shared_ucol->end()) {
          u_dis_col = it->second;
        }
      }

      // ── Legacy discharge fallback (no CommitmentLP) ────────────
      // Migrate ``Generator.pmin`` from a static col floor to a
      // u-gated row.  ``u_discharge`` exists only when the discharge
      // envelope is non-degenerate (pmax > 0).
      if (legacy_commitment && shared_ucol == nullptr && block_pmax > 0.0) {
        lp.col_at(gcol).lowb = 0.0;
        const std::array<BlockUid, 1> u_disc_blocks {buid};
        const auto u_disc = sc.add_integer_col(
            lp,
            IntegerVariable::key(scenario,
                                 stage,
                                 Element::class_name,
                                 uid(),
                                 UDischargeName,
                                 IntegerScope::Block,
                                 buid),
            SparseCol {
                .lowb = 0.0,
                .uppb = 1.0,
                .cost = 0.0,
                .class_name = Element::class_name.full_name(),
                .variable_name = UDischargeName,
                .variable_uid = uid(),
                .context = block_ctx,
            },
            mode_domain,
            IntegerScope::Block,
            buid,
            std::span<const BlockUid> {u_disc_blocks});
        u_dis_col = u_disc;
        require_finite_mode_bound(block_pmax, "pmax", "discharge");
        {
          auto row =
              SparseRow {
                  .class_name = Element::class_name.full_name(),
                  .constraint_name = DischargeUpperName,
                  .variable_uid = uid(),
                  .context = block_ctx,
              }
                  .less_equal(0.0);
          row[gcol] = 1.0;
          row[u_disc] = -block_pmax;
          static_cast<void>(lp.add_row(std::move(row)));
        }
        if (block_pmin > 0.0) {
          auto row =
              SparseRow {
                  .class_name = Element::class_name.full_name(),
                  .constraint_name = DischargeLowerName,
                  .variable_uid = uid(),
                  .context = block_ctx,
              }
                  .greater_equal(0.0);
          row[gcol] = 1.0;
          row[u_disc] = -block_pmin;
          static_cast<void>(lp.add_row(std::move(row)));
        }
      }

      // ── Charge side: the charge-mode Commitment status when present
      // (its CommitmentLP already gates the load), else the converter's
      // own ``u_charge`` mode binary gating ``Demand.lmin`` / ``lmax``.
      if (charge_cmt != nullptr) {
        u_chg_col = charge_cmt->lookup_status_col(scenario, stage, buid);
      } else if (block_lmax > 0.0) {
        lp.col_at(dcol).lowb = 0.0;
        const std::array<BlockUid, 1> u_chg_blocks {buid};
        const auto u_chg = sc.add_integer_col(
            lp,
            IntegerVariable::key(scenario,
                                 stage,
                                 Element::class_name,
                                 uid(),
                                 UChargeName,
                                 IntegerScope::Block,
                                 buid),
            SparseCol {
                .lowb = 0.0,
                .uppb = 1.0,
                .cost = 0.0,
                .class_name = Element::class_name.full_name(),
                .variable_name = UChargeName,
                .variable_uid = uid(),
                .context = block_ctx,
            },
            mode_domain,
            IntegerScope::Block,
            buid,
            std::span<const BlockUid> {u_chg_blocks});
        u_chg_col = u_chg;
        require_finite_mode_bound(block_lmax, "lmax", "charge");
        {
          auto row =
              SparseRow {
                  .class_name = Element::class_name.full_name(),
                  .constraint_name = ChargeUpperName,
                  .variable_uid = uid(),
                  .context = block_ctx,
              }
                  .less_equal(0.0);
          row[dcol] = 1.0;
          row[u_chg] = -block_lmax;
          static_cast<void>(lp.add_row(std::move(row)));
        }
        if (block_lmin > 0.0) {
          auto row =
              SparseRow {
                  .class_name = Element::class_name.full_name(),
                  .constraint_name = ChargeLowerName,
                  .variable_uid = uid(),
                  .context = block_ctx,
              }
                  .greater_equal(0.0);
          row[dcol] = 1.0;
          row[u_chg] = -block_lmin;
          static_cast<void>(lp.add_row(std::move(row)));
        }
      }

      // ── Charge/discharge exclusivity: u_charge + u_discharge ≤ 1 ──
      if (exclusive && u_chg_col && u_dis_col) {
        // The modes are exclusive only if each status really gates its
        // column: a shared commitment status (uc_<bat>_gen / _dem) on an
        // unbounded column has no gate row (CommitmentLP omits the
        // vacuous `p <= inf*u`), so the exclusivity would be void.
        require_finite_mode_bound(block_pmax, "pmax", "discharge");
        require_finite_mode_bound(block_lmax, "lmax", "charge");
        auto row =
            SparseRow {
                .pin_scale = true,  // pure commitment logic
                .class_name = Element::class_name.full_name(),
                .constraint_name = ChargeDischargeExclusiveName,
                .variable_uid = uid(),
                .context = block_ctx,
            }
                .less_equal(1.0);
        row[*u_chg_col] = 1.0;
        row[*u_dis_col] = 1.0;
        static_cast<void>(lp.add_row(std::move(row)));
      }
    }
  }

  // Single charge/discharge mode binary (opt-in).  A mode commitment
  // (``Converter.commitment``, a charge-mode Commitment, or a binary
  // discharge Commitment on the generator) already owns the exclusivity.
  {
    bool committed = legacy_commitment || charge_cmt != nullptr;
    if (!committed) {
      const auto gen_index = sc.element_index(generator_sid());
      committed = std::ranges::any_of(
          sc.elements<CommitmentLP>(),
          [&](const CommitmentLP& cmt)
          {
            return cmt.targets_generator()
                && sc.element_index(cmt.generator_sid()) == gen_index
                && !cmt.commitment().relax.value_or(false);
          });
    }
    add_mode_binary(sc,
                    scenario,
                    stage,
                    lp,
                    gen_cols,
                    demand_cols,
                    {
                        .committed = committed,
                        .signed_flow = signed_flow,
                    });
  }

  // storing the indices for this scenario and stage
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  capacity_rows[st_key] = std::move(crows);
  generation_rows[st_key] = std::move(grows);
  demand_rows[st_key] = std::move(drows);

  // Register converter attributes as aliases onto the associated
  // generator / demand per-block column maps (lifetime: generator &
  // demand outlive this call and the SimulationLP registry).
  //   discharge -> generator.generation
  //   charge    -> demand.load
  if (!gen_cols.empty()) {
    sc.add_ampl_variable(
        ampl_name, uid(), BatteryLP::DischargeName, scenario, stage, gen_cols);
  }
  if (!demand_cols.empty()) {
    sc.add_ampl_variable(
        ampl_name, uid(), BatteryLP::ChargeName, scenario, stage, demand_cols);
  }

  return true;
}

bool ConverterLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();

  out.add_row_dual(cname, GenerationName, id(), generation_rows);
  out.add_row_dual(cname, DemandName, id(), demand_rows);
  out.add_row_dual(cname, CapacityName, id(), capacity_rows);
  out.add_row_dual(cname, PowerEnvelopeName, id(), power_envelope_rows);
  // Single mode binary: z per block, and the duals of its bound rows.
  // After a MIP the fixed-integer pricing LP (`pricing_mode = fixed`)
  // holds z at the incumbent, so a nonzero `mode_charge_dual` /
  // `mode_discharge_dual` marks a block whose bus price is conditional
  // on the fixed mode (an arbitrage rent the mode blocks).
  out.add_col_sol_integer(cname, ModeName, id(), mode_cols_);
  out.add_row_dual(cname, ModeDischargeName, id(), mode_discharge_rows_);
  out.add_row_dual(cname, ModeChargeName, id(), mode_charge_rows_);
  out.add_row_dual(
      cname, ReserveUpHeadroomName, id(), reserve_up_headroom_rows);
  out.add_row_dual(
      cname, ReserveDnHeadroomName, id(), reserve_dn_headroom_rows);
  out.add_row_dual(cname, ReserveUpEnergyName, id(), reserve_up_energy_rows);
  out.add_row_dual(cname, ReserveDnEnergyName, id(), reserve_dn_energy_rows);
  static constexpr auto rp_cname =
      ReserveProvisionLP::Element::class_name.full_name();
  for (const auto& sc : reserve_split_cols_) {
    out.add_col_sol(rp_cname, ReserveUpDischargeName, sc.id, sc.up_dis);
    out.add_col_sol(rp_cname, ReserveUpChargeName, sc.id, sc.up_chg);
    out.add_col_sol(rp_cname, ReserveDnDischargeName, sc.id, sc.dn_dis);
    out.add_col_sol(rp_cname, ReserveDnChargeName, sc.id, sc.dn_chg);
  }

  return CapacityBase::add_to_output(out);
}

namespace
{
/// The single-signed-flow no-op of the mode binary is logged once per
/// process (every converter of every LP hits the same branch): true only
/// on the first call.
[[nodiscard]] bool first_mode_binary_signed_flow_note() noexcept
{
  static std::atomic<bool> logged {false};
  return !logged.exchange(true);
}
}  // namespace

/**
 * Single charge/discharge mode binary.  Per block, with ``g`` / ``d`` the
 * synthetic discharge-generator / charge-demand columns and ``Pd`` /
 * ``Pc`` their hard upper bounds:
 *
 *   mode_discharge:  g − Pd·z ≤ 0
 *   mode_charge:     d + Pc·z ≤ Pc        (d ≤ Pc·(1 − z))
 *
 * z ∈ {0, 1} (relaxed in a continuous phase).  Idle (g = d = 0) is
 * feasible for either z.  One integer is enough because the battery has
 * no minimum charge / discharge level here; with floors use
 * ``commitment`` (two independent mode binaries, a floor gated by each).
 */
void ConverterLP::add_mode_binary(SystemContext& sc,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  LinearProblem& lp,
                                  const BIndexHolder<ColIndex>& gen_cols,
                                  const BIndexHolder<ColIndex>& demand_cols,
                                  ModeContext mode)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();

  const auto& own = converter().mode_binary;
  const bool explicit_on = own.value_or(false);
  if (own.has_value() ? !*own : !sc.options().battery_mode_binary()) {
    return;
  }
  if (mode.committed) {
    if (explicit_on) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "mode_binary",
                  .value = "true",
                  .expected = "false or unset with a mode commitment",
                  .detail = "the converter already has mode commitment "
                            "binaries (commitment / a mode Commitment); "
                            "use one exclusivity form, not both",
              });
    }
    return;  // global option: the commitment keeps its own form
  }
  if (mode.signed_flow) {
    if (first_mode_binary_signed_flow_note()) {
      SPDLOG_INFO(
          "battery mode_binary: no-op under one signed charge/discharge "
          "flow (model_options.lossless); there is nothing to exclude");
    }
    return;
  }
  // `skip_commitment` (LP levels): no commitment binaries at all.
  if (sc.options().model_options().skip_commitment.value_or(
          DefaultRef<Bool> {"model", "skip-commitment"}))
  {
    return;
  }

  // Integer only where commitments are integer.
  const auto domain = sc.simulation().phase_is_continuous(stage)
      ? IntegerDomain::Relaxed
      : IntegerDomain::Binary;
  const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);
  const auto finite = [&](double v)
  { return std::isfinite(v) && !is_infinity(v, inf_lim); };

  BIndexHolder<ColIndex> zcols;
  BIndexHolder<RowIndex> dis_rows;
  BIndexHolder<RowIndex> chg_rows;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto gcol_it = gen_cols.find(buid);
    const auto dcol_it = demand_cols.find(buid);
    if (gcol_it == gen_cols.end() || dcol_it == demand_cols.end()) {
      continue;  // one direction elided: nothing to exclude
    }
    const auto gcol = gcol_it->second;
    const auto dcol = dcol_it->second;
    const double pd_max = lp.get_col_uppb(gcol);
    const double pc_max = lp.get_col_uppb(dcol);
    if (pd_max <= 0.0 || pc_max <= 0.0) {
      continue;  // one direction closed: nothing to exclude
    }
    const bool floored =
        lp.get_col_lowb(gcol) > 0.0 || lp.get_col_lowb(dcol) > 0.0;
    const bool bounded = finite(pd_max) && finite(pc_max);
    if (floored || !bounded) {
      if (explicit_on) {
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = floored ? "pmin_charge / pmin_discharge"
                                     : "pmax_charge / pmax_discharge",
                    .value = floored ? "> 0" : "unbounded",
                    .expected = floored
                        ? "0 with mode_binary (use commitment for floors)"
                        : "a finite rating of both sides",
                    .detail = floored
                        ? "one mode binary cannot gate a minimum charge / "
                          "discharge level; set commitment = true (two "
                          "independent mode binaries) instead"
                        : "the mode rows take the power rating as big-M",
                    .block = buid,
                });
      }
      continue;  // global option: this block keeps its own form
    }

    const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
    const std::array<BlockUid, 1> z_blocks {buid};
    const auto zcol =
        sc.add_integer_col(lp,
                           IntegerVariable::key(scenario,
                                                stage,
                                                Element::class_name,
                                                uid(),
                                                ModeName,
                                                IntegerScope::Block,
                                                buid),
                           SparseCol {
                               .lowb = 0.0,
                               .uppb = 1.0,
                               .cost = 0.0,
                               .class_name = Element::class_name.full_name(),
                               .variable_name = ModeName,
                               .variable_uid = uid(),
                               .context = ctx,
                           },
                           domain,
                           IntegerScope::Block,
                           buid,
                           std::span<const BlockUid> {z_blocks});
    zcols[buid] = zcol;
    {
      auto row =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = ModeDischargeName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .less_equal(0.0);
      row[gcol] = 1.0;
      row[zcol] = -pd_max;
      dis_rows[buid] = lp.add_row(std::move(row));
    }
    {
      auto row =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = ModeChargeName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .less_equal(pc_max);
      row[dcol] = 1.0;
      row[zcol] = pc_max;
      chg_rows[buid] = lp.add_row(std::move(row));
    }
  }

  if (zcols.empty()) {
    return;
  }
  sc.add_ampl_variable(ampl_name, uid(), ModeName, scenario, stage, zcols);
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  mode_cols_[st_key] = std::move(zcols);
  mode_discharge_rows_[st_key] = std::move(dis_rows);
  mode_charge_rows_[st_key] = std::move(chg_rows);
}

std::vector<ColIndex> ConverterLP::reserve_split_columns() const
{
  std::vector<ColIndex> cols;
  const auto collect = [&](const STBIndexHolder<ColIndex>& h)
  {
    for (const auto& [st, by_block] : h) {
      for (const auto& [buid, col] : by_block) {
        cols.push_back(col);
      }
    }
  };
  for (const auto& sc : reserve_split_cols_) {
    collect(sc.up_dis);
    collect(sc.up_chg);
    collect(sc.dn_dis);
    collect(sc.dn_chg);
  }
  return cols;
}

bool is_native_bess_reserve_generator(const SystemContext& sc,
                                      const GeneratorLP& gen)
{
  for (const auto& conv : sc.elements<ConverterLP>()) {
    try {
      if (&sc.element<GeneratorLP>(conv.generator_sid()) != &gen) {
        continue;
      }
      const auto& bat = sc.element<BatteryLP>(conv.battery_sid());
      return bat.battery().reserve_sustain_hours.has_value();
    } catch (const std::exception&) {
      continue;  // converter partner not in the LP
    }
  }
  return false;
}

/**
 * Native BESS reserve rows.  With ``pd`` / ``pc`` the synthetic
 * discharge-generator / charge-demand columns, ``e`` the end-of-block
 * SoC column and ``Σr`` the sum over every ReserveProvision of this
 * battery's discharge generator:
 *
 *   reserve_up_headroom:  pd − pc + Σ r_up ≤ Pd_max
 *   reserve_dn_headroom:  pc [− pd] + Σ r_dn ≤ Pc_max
 *   reserve_up_energy:    e − (T/ηd)·Σ r_up ≥ e_lowb      (T > 0)
 *   reserve_dn_energy:    e + T·ηc·Σ r_dn  ≤ e_uppb      (T > 0)
 *
 * Pd_max / Pc_max / e bounds are the hard per-block column bounds.  The
 * reserve columns enter a bus balance only through the expected
 * deployment energy (`reserve_energy_usage_*` / `ur|dr_energy_usage`):
 * the energy a deployment moves into or out of the state of charge also
 * crosses the battery's bus, as a withdrawal (down: the battery charges
 * more or discharges less) or an injection (up), so the deployment never
 * creates or destroys energy.  The up rows
 * reward withdrawals / penalise injections (they can only raise a bus
 * price); the default (no discharge credit) down headroom never rewards
 * an injection.
 */
void ConverterLP::add_signed_block(LinearProblem& lp,
                                   const SignedBlock& b,
                                   BIndexHolder<RowIndex>& crows) const
{
  const auto cname = Element::class_name.full_name();
  const SignedFlowLabels labels {
      .class_name = cname,
      .uid = uid(),
      .context = b.context,
  };
  auto& gen = lp.col_at(b.generation);
  auto& load = lp.col_at(b.load);
  auto& fout = lp.col_at(b.fout);
  auto& finp = lp.col_at(b.finp);

  const double cap = b.capacity.value_or(LinearProblem::DblMax);
  auto [low, upp] =
      signed_flow_bounds(gen.lowb,
                         std::min(gen.uppb, cap),
                         load.lowb,
                         std::min({load.uppb, b.rate * finp.uppb, cap}));
  static constexpr double unrated = 1e20;
  low = low <= -unrated ? -lp.infinity() : low;
  upp = upp >= unrated ? lp.infinity() : upp;

  const double pos = gen.cost + (fout.cost / b.rate);
  // A credit for the served charge energy would pay for nothing: none.
  const double neg = std::max(load.cost + (finp.cost / b.rate), 0.0);

  gen.lowb = low;
  gen.uppb = upp;
  gen.cost = 0.0;
  fout.lowb = low <= -unrated ? -lp.infinity() : std::min(low / b.rate, 0.0);
  fout.cost = 0.0;
  for (auto* col : {&load, &finp}) {
    col->lowb = 0.0;
    col->uppb = 0.0;
    col->cost = 0.0;
  }
  add_signed_flow_cost(lp, b.generation, pos, neg, labels);

  lp.add_signed_flow({
      .flow = b.generation,
      .closed = b.load,
      .capacity_col = b.capacity_col,
      .labels = labels,
  });
  lp.add_signed_flow({
      .flow = b.fout,
      .closed = b.finp,
      .capacity_col = b.capacity_col,
      .capacity_ratio = 1.0 / b.rate,
      .labels =
          {
              .class_name = BatteryLP::Element::class_name.full_name(),
              .uid = fout.variable_uid,
              .context = b.context,
          },
  });

  if (!b.capacity_col) {
    return;
  }
  // |flow| ≤ capainst, one row per direction.
  const auto add_capacity = [&](std::string_view name, double sign)
  {
    auto row =
        SparseRow {
            .class_name = cname,
            .constraint_name = name,
            .variable_uid = uid(),
            .context = b.context,
        }
            .greater_equal(0.0);
    row[*b.capacity_col] = 1.0;
    row[b.generation] = sign;
    const auto index = lp.add_row(std::move(row));
    lp.mark_signed_row(index);
    return index;
  };
  crows[std::get<BlockUid>(b.context)] = add_capacity(CapacityName, -1.0);
  std::ignore = add_capacity(CapacityChargeName, 1.0);
}

void ConverterLP::add_signed_floor(SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   LinearProblem& lp,
                                   BlockUid buid,
                                   const SignedFloor& f) const
{
  // q = ±flow is the power in the gated mode: q ∈ [−opposite, rating].
  const double sign = f.charging ? -1.0 : 1.0;
  const double low = lp.get_col_lowb(f.flow);
  const double upp = lp.get_col_uppb(f.flow);
  const double rating = f.charging ? -low : upp;
  const double opposite = std::max(f.charging ? upp : -low, 0.0);
  if (rating <= 0.0) {
    return;
  }
  const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);
  if (is_infinity(rating, inf_lim) || is_infinity(opposite, inf_lim)) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = f.charging ? "pmin_charge" : "pmin_discharge",
                .value = std::format("{} MW", f.floor),
                .expected = "finite pmax_charge and pmax_discharge",
                .detail = "a conditional floor on one signed flow needs both "
                          "ratings (big-M of the mode row)",
                .block = buid,
            });
  }

  const auto context = make_block_context(scenario.uid(), stage.uid(), buid);
  const auto name = f.charging ? UChargeName : UDischargeName;
  const std::array<BlockUid, 1> mode_blocks {buid};
  const auto mode = sc.add_integer_col(
      lp,
      IntegerVariable::key(scenario,
                           stage,
                           Element::class_name,
                           uid(),
                           name,
                           IntegerScope::Block,
                           buid),
      SparseCol {
          .lowb = 0.0,
          .uppb = 1.0,
          .cost = 0.0,
          .class_name = Element::class_name.full_name(),
          .variable_name = name,
          .variable_uid = uid(),
          .context = context,
      },
      sc.simulation().phase_is_continuous(stage) ? IntegerDomain::Relaxed
                                                 : IntegerDomain::Binary,
      IntegerScope::Block,
      buid,
      std::span<const BlockUid> {mode_blocks});

  const auto mode_row = [&](std::string_view row_name, double coeff)
  {
    auto row = SparseRow {
        .class_name = Element::class_name.full_name(),
        .constraint_name = row_name,
        .variable_uid = uid(),
        .context = context,
    };
    row[f.flow] = sign;
    row[mode] = coeff;
    return row;
  };
  // q ≤ rating·u
  auto upper =
      mode_row(f.charging ? ChargeUpperName : DischargeUpperName, -rating);
  lp.mark_signed_row(lp.add_row(std::move(upper.less_equal(0.0))));
  // q ≥ floor·u − opposite·(1 − u)
  auto lower = mode_row(f.charging ? ChargeLowerName : DischargeLowerName,
                        -(f.floor + opposite));
  lp.mark_signed_row(lp.add_row(std::move(lower.greater_equal(-opposite))));
}

void ConverterLP::add_native_reserve_rows(const SystemContext& sc,
                                          const ScenarioLP& scenario,
                                          const StageLP& stage,
                                          LinearProblem& lp,
                                          const GeneratorLP& gen,
                                          const DemandLP& dem,
                                          const BatteryLP& bat)
{
  const double sustain_h =
      std::max(0.0, bat.battery().reserve_sustain_hours.value_or(0.0));
  const bool dn_credit = bat.battery().reserve_discharge_credit.value_or(false);

  std::vector<const ReserveProvisionLP*> provisions;
  for (const auto& rp : sc.elements<ReserveProvisionLP>()) {
    try {
      if (rp.has_generator()
          && &sc.element<GeneratorLP>(rp.generator_sid()) == &gen)
      {
        provisions.push_back(&rp);
      }
    } catch (const std::exception&) {
      continue;
    }
  }
  if (provisions.empty()) {
    return;
  }

  auto&& gen_cols = gen.lookup_generation_cols(scenario, stage);
  auto&& demand_cols = dem.lookup_load_cols(scenario, stage);
  const BIndexHolder<ColIndex>* energy_cols = nullptr;
  try {
    energy_cols = &bat.energy_cols_at(scenario, stage);
  } catch (const std::exception&) {
    energy_cols = nullptr;
  }

  // Battery-level default; a provision's `ur/dr_energy_usage` overrides.
  const double usage_up = bat.battery().reserve_energy_usage_up.value_or(0.0);
  const double usage_dn = bat.battery().reserve_energy_usage_down.value_or(0.0);
  const bool any_usage = usage_up > 0.0 || usage_dn > 0.0
      || std::ranges::any_of(provisions,
                             [](const ReserveProvisionLP* rp)
                             { return rp->has_energy_usage(); });
  const BIndexHolder<RowIndex>* energy_rows = nullptr;
  const BIndexHolder<ColIndex>* fout_cols = nullptr;
  const BIndexHolder<ColIndex>* finp_cols = nullptr;
  if (any_usage) {
    try {
      energy_rows = &bat.energy_rows_at(scenario, stage);
      fout_cols = &bat.fout_cols_at(scenario, stage);
      finp_cols = &bat.finp_cols_at(scenario, stage);
    } catch (const std::exception&) {
      energy_rows = nullptr;
    }
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto cname = Element::class_name.full_name();

  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    std::vector<ColIndex> ups;
    std::vector<ColIndex> dns;
    for (const auto* rp : provisions) {
      if (const auto c = rp->lookup_up_provision_col(scenario, stage, buid)) {
        ups.push_back(*c);
      }
      if (const auto c = rp->lookup_dn_provision_col(scenario, stage, buid)) {
        dns.push_back(*c);
      }
    }
    if (ups.empty() && dns.empty()) {
      continue;
    }
    const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
    const auto gcol_it = gen_cols.find(buid);
    const auto dcol_it = demand_cols.find(buid);
    const bool has_g = gcol_it != gen_cols.end();
    const bool has_d = dcol_it != demand_cols.end();
    const double pd_max = has_g ? lp.get_col_uppb(gcol_it->second) : 0.0;
    // A signed flow holds the charge rating as its negative lower bound.
    const double pc_max =
        std::max(has_d ? lp.get_col_uppb(dcol_it->second) : 0.0,
                 has_g ? -lp.get_col_lowb(gcol_it->second) : 0.0);
    // An unrated side (the 1e20 / DblMax "no rating" sentinel) makes the
    // headroom row vacuous: omit it rather than emit an infinite RHS.
    const auto unrated = [&](double v)
    { return v >= 1e19 || is_infinity(v, lp.infinity()); };
    // With the per-side split (Max Response caps) the side rows imply the
    // aggregate headroom row (their sum, via r = r_dis + r_chg): emitting
    // both makes the rows linearly dependent and the headroom duals
    // ambiguous, so the aggregate row is skipped for that direction.
    const auto split_dir = [&](bool upward)
    {
      return !(upward ? ups : dns).empty()
          && std::ranges::any_of(provisions,
                                 [upward](const ReserveProvisionLP* rp)
                                 { return rp->has_response_caps(upward); });
    };
    // One signed flow has no sides to split: the aggregate row holds.
    const bool signed_flow = sc.options().lossless() && same_bus(sc, gen, dem);
    const bool split_up = !signed_flow && split_dir(true);
    const bool split_dn = !signed_flow && split_dir(false);

    if (!ups.empty() && !split_up && !unrated(pd_max)) {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = ReserveUpHeadroomName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .less_equal(pd_max);
      if (has_g) {
        row[gcol_it->second] = 1.0;
      }
      if (has_d) {
        row[dcol_it->second] = -1.0;
      }
      for (const auto c : ups) {
        row[c] += 1.0;
      }
      reserve_up_headroom_rows[st_key][buid] = lp.add_row(std::move(row));
    }
    if (!dns.empty() && !split_dn && !unrated(pc_max)) {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = ReserveDnHeadroomName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .less_equal(pc_max);
      if (has_d) {
        row[dcol_it->second] = 1.0;
      }
      if (dn_credit && has_g) {
        row[gcol_it->second] = -1.0;
      }
      for (const auto c : dns) {
        row[c] += 1.0;
      }
      reserve_dn_headroom_rows[st_key][buid] = lp.add_row(std::move(row));
    }

    // PLEXOS Max Response / Max Charge Response: per-side split.
    const auto gcol = has_g ? std::optional {gcol_it->second} : std::nullopt;
    const auto dcol = has_d ? std::optional {dcol_it->second} : std::nullopt;
    for (const bool upward : {true, false}) {
      if (!(upward ? split_up : split_dn)) {
        continue;
      }
      add_native_reserve_split(
          scenario, stage, buid, lp, upward, provisions, gcol, dcol, dn_credit);
    }

    // Expected deployment energy charged to the SoC (replaces the PLEXOS
    // CF_GEN_COMP / CF_LOAD_COMP AUX battery) and to the bus balance with
    // the sign of the physical deployment: down = the battery takes the
    // energy from its bus, up = it gives it back.  Without the bus term
    // a down provision filled the SoC from nowhere (energy created).
    if (energy_rows != nullptr) {
      if (const auto erow_it = energy_rows->find(buid);
          erow_it != energy_rows->end())
      {
        const auto erow = erow_it->second;
        // Same coefficient as one MW of discharge ((1/ηd)·Δ) per MW of up
        // reserve, and as one MW of charge (−ηc·Δ) per MW of down.
        const auto unit_of =
            [&](const BIndexHolder<ColIndex>* cols) -> std::optional<double>
        {
          if (cols == nullptr) {
            return std::nullopt;
          }
          const auto it = cols->find(buid);
          if (it == cols->end()) {
            return std::nullopt;
          }
          return lp.get_coeff(erow, it->second);
        };
        const auto unit_up = unit_of(fout_cols);
        const auto unit_dn = unit_of(finp_cols);
        // Bus side: the balance row of the discharge (generator) and charge
        // (demand) columns and their coefficient there, so one MW of
        // deployment moves the bus exactly as one MW of discharge / charge.
        struct BusTerm
        {
          RowIndex row;
          double coef;
        };
        const auto bus_term_of =
            [&](const auto& elem,
                const std::optional<ColIndex>& col) -> std::optional<BusTerm>
        {
          if (!col) {
            return std::nullopt;
          }
          try {
            const auto& rows = sc.element<BusLP>(elem.bus_sid())
                                   .balance_rows_at(scenario, stage);
            const auto it = rows.find(buid);
            if (it == rows.end()) {
              return std::nullopt;
            }
            const double coef = lp.get_coeff(it->second, *col);
            if (coef == 0.0) {
              return std::nullopt;
            }
            return BusTerm {.row = it->second, .coef = coef};
          } catch (const std::exception&) {
            return std::nullopt;
          }
        };
        const auto bus_up = bus_term_of(
            gen, has_g ? std::optional {gcol_it->second} : std::nullopt);
        const auto bus_dn = bus_term_of(
            dem, has_d ? std::optional {dcol_it->second} : std::nullopt);
        // Split side columns of one provision at this block (present when
        // the direction has Max Response caps).
        const auto split_of = [&](const ReserveProvisionLP& rp, bool upward)
            -> std::pair<std::optional<ColIndex>, std::optional<ColIndex>>
        {
          const auto it = std::ranges::find(
              reserve_split_cols_, rp.uid(), &ReserveSplitCols::uid);
          if (it == reserve_split_cols_.end()) {
            return {};
          }
          const auto at = [&](const STBIndexHolder<ColIndex>& h)
          { return lookup_inner(h, scenario, stage, buid); };
          return upward ? std::pair {at(it->up_dis), at(it->up_chg)}
                        : std::pair {at(it->dn_dis), at(it->dn_chg)};
        };
        // Deployed energy per MW of reserve: up via more discharge
        // (+Δ/ηd, the discharge unit) or via less charge (−(−ηc·Δ), the
        // negated charge unit); down via more charge (−ηc·Δ) or via less
        // discharge (−Δ/ηd).  Without the split the whole provision takes
        // the primary side's coefficient.
        for (const auto* rp : provisions) {
          for (const bool upward : {true, false}) {
            const auto primary = upward ? unit_up : unit_dn;
            const auto other = upward ? unit_dn : unit_up;
            const auto& bus_primary = upward ? bus_up : bus_dn;
            const auto& bus_other = upward ? bus_dn : bus_up;
            if (!primary) {
              continue;
            }
            const auto c = upward
                ? rp->lookup_up_provision_col(scenario, stage, buid)
                : rp->lookup_dn_provision_col(scenario, stage, buid);
            if (!c) {
              continue;
            }
            const double a = rp->energy_usage(upward, stage.uid(), buid)
                                 .value_or(upward ? usage_up : usage_dn);
            if (a <= 0.0) {
              continue;
            }
            const auto [dis_c, chg_c] = split_of(*rp, upward);
            if (!dis_c && !chg_c) {
              lp.set_coeff(erow, *c, a * *primary);
              if (bus_primary) {
                lp.set_coeff(bus_primary->row, *c, a * bus_primary->coef);
              }
              continue;
            }
            // Up: discharge side = primary, charge side = −other.
            // Down: charge side = primary, discharge side = −other.
            const auto& primary_side = upward ? dis_c : chg_c;
            const auto& other_side = upward ? chg_c : dis_c;
            if (primary_side) {
              lp.set_coeff(erow, *primary_side, a * *primary);
              if (bus_primary) {
                lp.set_coeff(
                    bus_primary->row, *primary_side, a * bus_primary->coef);
              }
            }
            if (other_side && other) {
              lp.set_coeff(erow, *other_side, -a * *other);
              if (bus_other) {
                lp.set_coeff(bus_other->row, *other_side, -a * bus_other->coef);
              }
            }
          }
        }
      }
    }

    if (sustain_h <= 0.0 || energy_cols == nullptr) {
      continue;
    }
    const auto ecol_it = energy_cols->find(buid);
    if (ecol_it == energy_cols->end()) {
      continue;
    }
    const auto ecol = ecol_it->second;
    if (!ups.empty()) {
      const double eta_d =
          bat.param_output_efficiency(stage.uid(), buid).value_or(1.0);
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = ReserveUpEnergyName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .greater_equal(lp.get_col_lowb(ecol));
      row[ecol] = 1.0;
      const double coef = eta_d > 0.0 ? sustain_h / eta_d : sustain_h;
      for (const auto c : ups) {
        row[c] -= coef;
      }
      reserve_up_energy_rows[st_key][buid] = lp.add_row(std::move(row));
    }
    if (!dns.empty()) {
      const double eta_c =
          bat.param_input_efficiency(stage.uid(), buid).value_or(1.0);
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = ReserveDnEnergyName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .less_equal(lp.get_col_uppb(ecol));
      row[ecol] = 1.0;
      for (const auto c : dns) {
        row[c] += sustain_h * eta_c;
      }
      reserve_dn_energy_rows[st_key][buid] = lp.add_row(std::move(row));
    }
  }
}

void ConverterLP::add_native_reserve_split(
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid,
    LinearProblem& lp,
    bool upward,
    const std::vector<const ReserveProvisionLP*>& provisions,
    std::optional<ColIndex> gcol,
    std::optional<ColIndex> dcol,
    bool dn_credit)
{
  const auto cname = Element::class_name.full_name();
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
  // Down reserve from the discharge side only with the credit flag.
  const bool dis_side = upward || dn_credit;
  const auto dis_name =
      upward ? ReserveUpDischargeName : ReserveDnDischargeName;
  const auto chg_name = upward ? ReserveUpChargeName : ReserveDnChargeName;
  static constexpr auto rp_cname =
      ReserveProvisionLP::Element::class_name.full_name();

  // Side rows.  Up: pd + Σr_dis ≤ Pd, Σr_chg − pc ≤ 0.
  //           Down: Σr_dis − pd ≤ 0, pc + Σr_chg ≤ Pc.
  auto dis_row =
      SparseRow {
          .class_name = cname,
          .constraint_name = dis_name,
          .variable_uid = uid(),
          .context = ctx,
      }
          .less_equal(upward && gcol ? lp.get_col_uppb(*gcol) : 0.0);
  auto chg_row =
      SparseRow {
          .class_name = cname,
          .constraint_name = chg_name,
          .variable_uid = uid(),
          .context = ctx,
      }
          .less_equal(!upward && dcol ? lp.get_col_uppb(*dcol) : 0.0);
  if (gcol) {
    dis_row[*gcol] = upward ? 1.0 : -1.0;
  }
  if (dcol) {
    chg_row[*dcol] = upward ? -1.0 : 1.0;
  }

  bool any_dis = false;
  for (const auto* rp : provisions) {
    const auto rcol = upward
        ? rp->lookup_up_provision_col(scenario, stage, buid)
        : rp->lookup_dn_provision_col(scenario, stage, buid);
    if (!rcol) {
      continue;
    }
    const auto caps = rp->response_caps(upward, stage.uid(), buid);
    auto& out_cols = split_cols_of(*rp);
    // Labelled per provision: one battery may carry several capped
    // provisions (CPF + CSF + CTF) in the same direction.
    auto split =
        SparseRow {
            .class_name = rp_cname,
            .constraint_name = upward ? ReserveUpSplitName : ReserveDnSplitName,
            .variable_uid = rp->uid(),
            .context = ctx,
        }
            .equal(0.0);
    split[*rcol] = 1.0;
    if (dis_side) {
      const auto dcol_r = lp.add_col({
          .uppb = caps.discharge.value_or(DblMax),
          .class_name = rp_cname,
          .variable_name = dis_name,
          .variable_uid = rp->uid(),
          .context = ctx,
      });
      split[dcol_r] = -1.0;
      dis_row[dcol_r] = 1.0;
      any_dis = true;
      (upward ? out_cols.up_dis : out_cols.dn_dis)[st_key][buid] = dcol_r;
    }
    const auto ccol_r = lp.add_col({
        .uppb = caps.charge.value_or(DblMax),
        .class_name = rp_cname,
        .variable_name = chg_name,
        .variable_uid = rp->uid(),
        .context = ctx,
    });
    split[ccol_r] = -1.0;
    chg_row[ccol_r] = 1.0;
    (upward ? out_cols.up_chg : out_cols.dn_chg)[st_key][buid] = ccol_r;
    std::ignore = lp.add_row(std::move(split));
  }
  // A side row whose RHS is the unrated sentinel is vacuous: omit it.
  const auto unrated = [&](const SparseRow& row)
  { return row.uppb >= 1e19 || is_infinity(row.uppb, lp.infinity()); };
  if (any_dis && !unrated(dis_row)) {
    std::ignore = lp.add_row(std::move(dis_row));
  }
  if (!unrated(chg_row)) {
    std::ignore = lp.add_row(std::move(chg_row));
  }
}

ConverterLP::ReserveSplitCols& ConverterLP::split_cols_of(
    const ReserveProvisionLP& rp)
{
  const auto it =
      std::ranges::find(reserve_split_cols_, rp.uid(), &ReserveSplitCols::uid);
  if (it != reserve_split_cols_.end()) {
    return *it;
  }
  return reserve_split_cols_.emplace_back(ReserveSplitCols {
      .uid = rp.uid(),
      .id = rp.id(),
      .up_dis = {},
      .up_chg = {},
      .dn_dis = {},
      .dn_chg = {},
  });
}

}  // namespace gtopt
