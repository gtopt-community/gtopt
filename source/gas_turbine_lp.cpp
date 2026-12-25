/**
 * @file      gas_turbine_lp.cpp
 * @brief     Implementation of GasTurbineLP (fuel term + pressure gate)
 * @date      Mon Nov 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>

#include <gtopt/ampl_variable.hpp>
#include <gtopt/carrier_generator_link_lp.hpp>
#include <gtopt/coupler_fail_closed.hpp>
#include <gtopt/gas_node_lp.hpp>
#include <gtopt/gas_physics.hpp>
#include <gtopt/gas_turbine_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

GasTurbineLP::GasTurbineLP(const GasTurbine& gt, const InputContext& ic)
    : ObjectLP<GasTurbine>(gt, ic, Element::class_name)
    , heat_rate_(ic, Element::class_name, id(), std::move(object().heat_rate))
{
}

bool GasTurbineLP::add_to_lp(SystemContext& sc,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();

  const auto& gt = gas_turbine();
  const auto& gen = sc.element<GeneratorLP>(GeneratorLPSId {gt.generator});
  const auto& node = sc.element<GasNodeLP>(GasNodeLPSId {gt.gas_node});
  // Fail-closed coupler (R2): the generator burns gas only through this
  // turbine; with the turbine or its gas node inactive the fuel row
  // cannot be written, so the generation is closed (no gas-free power).
  if (!is_active(stage) || !node.is_active(stage)) {
    close_producing_cols(lp, gen.lookup_generation_cols(scenario, stage));
    return true;
  }
  if (!gen.is_active(stage)) {
    return true;
  }
  const auto& blocks = stage.blocks();
  const auto stage_uid = stage.uid();
  const auto scen_uid = scenario.uid();
  const auto st_key = std::tuple {scen_uid, stage_uid};
  const auto& bal = node.balance_rows_at(scenario, stage);
  const auto& pi_cols = node.pi_cols_at(scenario, stage);

  const auto p_min = gt.min_pressure;
  const double band =
      gt.pressure_band.value_or(GasTurbine::default_pressure_band);
  // The capability slope divides by band (2 p_min − band): a band
  // outside (0, 2 p_min) (or p_min <= 0) puts inf / NaN in the matrix.
  // validate_planning rejects it; guarded for the library path.
  if (p_min
      && (!is_finite_positive(*p_min) || !is_finite_positive(band)
          || band >= 2.0 * *p_min))
  {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "pressure_band",
                .value = std::format("{} (min_pressure {})", band, *p_min),
                .expected = "min_pressure > 0 and pressure_band in "
                            "(0, 2 min_pressure)",
            });
  }
  const double p_nom = gt.nominal_pressure.value_or(0.0);
  const double out_min = gt.derate_min_output.value_or(0.0);

  BIndexHolder<ColIndex> gcols;
  BIndexHolder<double> hrs;
  BIndexHolder<RowIndex> grows;
  BIndexHolder<RowIndex> drows;
  // PAMPL `gas_turbine.fuel = heat_rate · P` (weighted single leg).
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> fuel_terms;
  map_reserve_all(blocks.size(), gcols, hrs, fuel_terms);
  if (p_min) {
    map_reserve_all(blocks.size(), grows, drows);
  }

  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const auto gcol = gen.lookup_generation_col(scenario, stage, buid);
    if (!gcol) {
      continue;  // zero-pmax block: no generation column
    }
    gcols[buid] = *gcol;
    const double hr = heat_rate_.at(stage_uid, buid).value_or(0.0);
    hrs[buid] = hr;
    if (hr != 0.0) {
      fuel_terms[buid] = {{*gcol, hr}};
      auto& brow = lp.row_at(bal.at(buid));
      brow[*gcol] = -hr;
      // Expected deployment of SRMC-priced up reserve burns gas from the
      // node too: the unit's SRMC holds no fuel (#1214).
      for (const auto& [rcol, coef] :
           reserve_activation_burn_legs(sc, gen, scenario, stage, buid, hr))
      {
        brow[rcol] -= coef;
      }
    }
    if (!p_min) {
      continue;
    }

    // Fuel-gas pressure gate: P ≤ s π + c (concave PWL in π).
    const double pmax =
        gen.param_pmax(stage_uid, buid).value_or(lp.col_at(*gcol).uppb);
    // The capability slopes scale with pmax and enter the gate rows as
    // coefficients (−s·π): an unbounded unit (the DblMax / solver-
    // infinity column bound) must not reach the matrix.
    if (!std::isfinite(pmax)
        || is_infinity(pmax, std::min(lp.infinity(), LinearProblem::DblMax)))
    {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "pmax",
                  .value = "unbounded",
                  .expected = "a finite Generator.pmax / capacity for the "
                              "fuel-gas pressure gate",
                  .detail = std::format(
                      "generator '{}' has no finite upper bound in block "
                      "{}; the pressure-gate slope scales with it",
                      gen.generator().name,
                      buid),
                  .block = buid,
              });
    }
    const auto cap =
        gas::plant_capability_rows(pmax, *p_min, band, p_nom, out_min);
    if (cap.derate_dropped) {
      warn_once_per_key(
          WarnKey {"GasTurbine:derate_dropped", uid()},
          "GasTurbine '{}': derate line steeper than the minimum-pressure "
          "ramp; derate row dropped (first at stage={} block={}).  Logged "
          "once per element.",
          gt.name,
          stage_uid,
          buid);
    }
    const auto ctx = make_block_context(scen_uid, stage_uid, buid);
    for (std::size_t i = 0; i < cap.rows.size(); ++i) {
      const auto& r = cap.rows[i];
      SparseRow row {
          .class_name = cname,
          .constraint_name = i == 0 ? PressureGateName : DerateName,
          .variable_uid = uid(),
          .context = ctx,
      };
      row[*gcol] = 1.0;
      row[pi_cols.at(buid)] = -r.slope;
      const auto ridx = lp.add_row(std::move(row).less_equal(r.intercept));
      if (i == 0) {
        grows[buid] = ridx;
      } else {
        drows[buid] = ridx;
      }
    }
  }

  if (sc.need_ampl_element_metadata(ampl_name, uid())) {
    AmplElementMetadata metadata;
    metadata.reserve(3);
    if (gt.type) {
      metadata.emplace_back(GasNodeLP::TypeKey, *gt.type);
    }
    metadata.emplace_back(GasNodeLP::GasNodeKey, ampl_metadata_uid(node.uid()));
    metadata.emplace_back(GeneratorKey, ampl_metadata_uid(gen.uid()));
    sc.register_ampl_element_metadata(ampl_name, uid(), std::move(metadata));
  }

  gen_cols_[st_key] = std::move(gcols);
  heat_rates_[st_key] = std::move(hrs);
  sc.add_ampl_variable(
      ampl_name, uid(), GenerationName, scenario, stage, gen_cols_.at(st_key));
  sc.add_ampl_variable(ampl_name, uid(), FuelName, scenario, stage, fuel_terms);
  if (!grows.empty()) {
    gate_rows_[st_key] = std::move(grows);
  }
  if (!drows.empty()) {
    derate_rows_[st_key] = std::move(drows);
  }
  return true;
}

bool GasTurbineLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  if (!gate_rows_.empty()) {
    out.add_row_dual(cname, PressureGateName, pid, gate_rows_);
  }
  if (!derate_rows_.empty()) {
    out.add_row_dual(cname, DerateName, pid, derate_rows_);
  }
  if (!out.emit_solution(cname)) {
    return true;
  }
  // Fuel burnt [km³/h] = heat_rate · P.
  STBIndexHolder<double> fuel;
  map_reserve(fuel, gen_cols_.size());
  for (const auto& [st_key, gcols] : gen_cols_) {
    const auto& hrs = heat_rates_.at(st_key);
    BIndexHolder<double> fv;
    map_reserve(fv, gcols.size());
    for (const auto& [buid, gcol] : gcols) {
      fv[buid] = hrs.at(buid) * out.primal(gcol);
    }
    fuel[st_key] = std::move(fv);
  }
  out.add_col_sol_values(cname, FuelName, pid, fuel);
  return true;
}

}  // namespace gtopt
