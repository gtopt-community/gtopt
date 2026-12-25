/**
 * @file      gas_compressor_lp.cpp
 * @brief     Implementation of GasCompressorLP (ratio rows + fuel model)
 * @date      Mon Nov 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

#include <gtopt/ampl_variable.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/gas_compressor_lp.hpp>
#include <gtopt/gas_node_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

namespace
{
constexpr double kDefaultEfficiency = 0.80;
constexpr double kDefaultDriverEfficiency = 0.33;
constexpr double kDefaultMotorEfficiency = 0.95;
/// Default operating flow as a fraction of fmax.
constexpr double kDefaultOpFlowFraction = 0.6;

/// Range [low, high] of one Saldarriaga plane over the boxes of Ψ, π_in
/// and π_out and the ratio / no-expand rows.
struct PlaneRange
{
  double low {0.0};
  double high {0.0};
};

/// Operating region of a station in one block.
struct StationBox
{
  double fmax {0.0};
  double in_low {0.0};
  double in_high {0.0};
  double out_low {0.0};
  double out_high {0.0};
  double ratio_sq {1.0};  ///< β̄²
  bool no_expand {false};  ///< π_out ≥ π_in holds
};

[[nodiscard]] PlaneRange plane_range(const gas::SaldarriagaPlane& pl,
                                     const StationBox& box)
{
  // d = π_out − r0 π_in
  double d_low = box.out_low - (pl.r0 * box.in_high);
  if (box.no_expand) {
    const double s = 1.0 - pl.r0;
    d_low = std::max(d_low, std::min(s * box.in_low, s * box.in_high));
  }
  const double s = box.ratio_sq - pl.r0;
  const double d_high = std::min(box.out_high - (pl.r0 * box.in_low),
                                 std::max(s * box.in_low, s * box.in_high));
  return {
      .low = std::min(0.0, pl.c_psi * box.fmax) + (pl.c_pi * d_low),
      .high = std::max(0.0, pl.c_psi * box.fmax) + (pl.c_pi * d_high),
  };
}
}  // namespace

GasCompressorLP::GasCompressorLP(const GasCompressor& cs,
                                 const InputContext& ic)
    : ObjectLP<GasCompressor>(cs, ic, Element::class_name)
    , m_lossless_(ic.system_context().options().lossless())
    , fmax_(ic, Element::class_name, id(), std::move(object().fmax))
    , vom_cost_(ic, Element::class_name, id(), std::move(object().vom_cost))
{
}

GasCompressorLP::FuelModel GasCompressorLP::fuel_model() const noexcept
{
  return m_lossless_
      ? FuelModel::none
      : gas_compressor().fuel_model_enum().value_or(FuelModel::none);
}

bool GasCompressorLP::is_electric() const noexcept
{
  return gas_compressor().drive_enum() == GasCompressorDrive::electric;
}

double GasCompressorLP::gamma() const
{
  const auto& c = gas_compressor();
  if (c.gamma) {
    return *c.gamma;
  }
  return gas::adiabatic_gamma(
      c.efficiency.value_or(kDefaultEfficiency),
      c.driver_efficiency.value_or(kDefaultDriverEfficiency),
      alpha());
}

double GasCompressorLP::fixed_fraction() const
{
  const auto& c = gas_compressor();
  if (c.fuel_fraction) {
    return *c.fuel_fraction;
  }
  return gamma() * (std::pow(max_ratio(), alpha()) - 1.0);
}

double GasCompressorLP::kappa() const
{
  const auto& c = gas_compressor();
  return gas::electric_kappa(
      c.driver_efficiency.value_or(kDefaultDriverEfficiency),
      c.motor_efficiency.value_or(kDefaultMotorEfficiency));
}

double GasCompressorLP::shaft_mw_per_fuel() const
{
  return gas::gas_lhv_mw_per_km3h()
      * gas_compressor().driver_efficiency.value_or(kDefaultDriverEfficiency);
}

bool GasCompressorLP::is_built(const SystemContext& sc,
                               const StageLP& stage) const
{
  const auto& cs = gas_compressor();
  return is_active(stage)
      && sc.element<GasNodeLP>(GasNodeLPSId {cs.gas_node_in}).is_active(stage)
      && sc.element<GasNodeLP>(GasNodeLPSId {cs.gas_node_out}).is_active(stage);
}

bool GasCompressorLP::add_to_lp(SystemContext& sc,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!is_active(stage)) {
    return true;
  }
  const auto& cs = gas_compressor();
  if (!cs.fuel_model_enum()) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "fuel_model",
                .value = cs.fuel_model.value_or(""),
                .expected = "none, fixed_fraction or saldarriaga",
            });
  }
  if (!cs.drive_enum()) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "drive",
                .value = cs.drive.value_or(""),
                .expected = "gas or electric",
            });
  }
  const auto& node_in = sc.element<GasNodeLP>(GasNodeLPSId {cs.gas_node_in});
  const auto& node_out = sc.element<GasNodeLP>(GasNodeLPSId {cs.gas_node_out});
  if (!node_in.is_active(stage) || !node_out.is_active(stage)) {
    return true;
  }
  if (sc.need_ampl_element_metadata(ampl_name, uid())) {
    AmplElementMetadata metadata;
    metadata.reserve(3);
    if (cs.type) {
      metadata.emplace_back(GasNodeLP::TypeKey, *cs.type);
    }
    metadata.emplace_back(GasNodeInKey, ampl_metadata_uid(node_in.uid()));
    metadata.emplace_back(GasNodeOutKey, ampl_metadata_uid(node_out.uid()));
    sc.register_ampl_element_metadata(ampl_name, uid(), std::move(metadata));
  }
  const auto& blocks = stage.blocks();
  if (blocks.empty()) {
    return true;
  }
  const auto stage_uid = stage.uid();
  const auto scen_uid = scenario.uid();
  const auto st_key = std::tuple {scen_uid, stage_uid};

  const auto fmax_opt = fmax_.at(stage_uid);
  if (!fmax_opt) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "fmax",
                .value = "unset",
                .expected = "the compressor capacity (required)",
            });
  }
  const double fmax = std::max(0.0, *fmax_opt);
  const double cr = max_ratio();
  const auto model = fuel_model();
  const bool electric = is_electric() && model != FuelModel::none;
  const bool bidirectional = cs.bidirectional.value_or(false);
  if (bidirectional && (cr > 1.0 + 1e-12 || model != FuelModel::none)) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "bidirectional",
                .value = "true",
                .expected = "max_ratio 1 and fuel_model 'none' (an open "
                            "valve)",
            });
  }
  // A bidirectional valve is π_out = π_in (ratio row + no-expand row).
  const bool allow_bypass = !bidirectional
      && cs.allow_bypass.value_or(model != FuelModel::saldarriaga);

  // Saldarriaga Taylor planes at the operating point(s).
  std::vector<gas::SaldarriagaPlane> planes;
  if (model == FuelModel::saldarriaga) {
    const double g = gamma();
    const double a = alpha();
    const double psi0 = cs.op_flow.value_or(kDefaultOpFlowFraction * fmax);
    const double p_in0 = cs.op_suction_pressure.value_or(
        0.5
        * (node_in.pmin_at(stage_uid)
           + node_in.pmax_at(stage_uid).value_or(node_in.pmin_at(stage_uid))));
    std::vector<double> betas = cs.op_ratio;
    if (betas.empty()) {
      betas.push_back(1.0 + (0.5 * (cr - 1.0)));
    }
    // The plane divides by the suction pressure² (default: mid suction
    // band, 0 for a node without a pressure range) and raises β0 to
    // α − 2 < 0.  validate_planning rejects explicit bad values;
    // guarded here for the defaults and the library path.
    if (!is_finite_positive(p_in0)) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "op_suction_pressure",
                  .value = std::format("{}", p_in0),
                  .expected = "> 0 (set it, or give gas_node_in a "
                              "pressure range)",
              });
    }
    planes.reserve(betas.size());
    for (const double b : betas) {
      if (!is_finite_positive(b)) {
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = "op_ratio",
                    .value = std::format("{}", b),
                    .expected = "finite and > 0",
                });
      }
      planes.push_back(gas::saldarriaga_plane(g, a, psi0, b, p_in0));
    }
  }
  const double gamma_ff =
      model == FuelModel::fixed_fraction ? fixed_fraction() : 0.0;
  const double kap = electric ? kappa() : 0.0;
  // Maintenance [$ per km³ of fuel]: money, 0 in the emissions objective.
  const double fuel_vom = reported_emission_cost(
      sc.options(),
      vom_cost_.at(stage_uid).value_or(0.0) * shaft_mw_per_fuel(),
      {});
  const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);
  const auto fuel_domain = sc.simulation().phase_is_continuous(stage)
      ? IntegerDomain::Relaxed
      : IntegerDomain::Binary;

  const BIndexHolder<RowIndex>* bus_rows = nullptr;
  if (electric) {
    if (!cs.bus) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "bus",
                  .value = "unset",
                  .expected = "a bus (drive 'electric')",
              });
    }
    const auto& bus = sc.element<BusLP>(BusLPSId {*cs.bus});
    if (bus.is_active(stage)) {
      bus_rows = &bus.balance_rows_at(scenario, stage);
    }
  }

  const auto& pin_cols = node_in.pi_cols_at(scenario, stage);
  const auto& pout_cols = node_out.pi_cols_at(scenario, stage);
  const auto& bal_in = node_in.balance_rows_at(scenario, stage);
  const auto& bal_out = node_out.balance_rows_at(scenario, stage);

  BIndexHolder<ColIndex> fcols;
  BIndexHolder<ColIndex> fuel_cols;
  BIndexHolder<ColIndex> pcols;
  BIndexHolder<RowIndex> rrows;
  BIndexHolder<ColIndex> pin_holder;
  BIndexHolder<ColIndex> pout_holder;
  map_reserve_all(blocks.size(), fcols, rrows, pin_holder, pout_holder);
  if (model == FuelModel::saldarriaga) {
    map_reserve(fuel_cols, blocks.size());
  }
  if (electric) {
    map_reserve(pcols, blocks.size());
  }

  for (const auto& [block_pos, block] : gtopt::compat::enumerate(blocks)) {
    const auto buid = block.uid();
    const auto ctx = make_block_context(scen_uid, stage_uid, buid);
    const auto pin = pin_cols.at(buid);
    const auto pout = pout_cols.at(buid);
    pin_holder[buid] = pin;
    pout_holder[buid] = pout;

    const auto f = lp.add_col(SparseCol {
        .lowb = bidirectional ? -fmax : 0.0,
        .uppb = fmax,
        .cost = CostHelper::block_ecost(
            scenario, stage, block, gamma_ff * fuel_vom),
        .class_name = cname,
        .variable_name = FlowName,
        .variable_uid = uid(),
        .context = ctx,
    });
    fcols[buid] = f;
    auto& brow_in = lp.row_at(bal_in.at(buid));
    // Gas drive with a fixed fraction draws (1 + γ_ff) Ψ at suction.
    brow_in[f] = -(1.0 + (electric ? 0.0 : gamma_ff));
    lp.row_at(bal_out.at(buid))[f] = 1.0;

    // ratio: π_out − β̄² π_in ≤ 0
    SparseRow ratio {
        .class_name = cname,
        .constraint_name = RatioName,
        .variable_uid = uid(),
        .context = ctx,
    };
    ratio[pout] = 1.0;
    ratio[pin] = -(cr * cr);
    rrows[buid] = lp.add_row(std::move(ratio).less_equal(0.0));

    if (!allow_bypass) {
      SparseRow noexp {
          .class_name = cname,
          .constraint_name = NoExpandName,
          .variable_uid = uid(),
          .context = ctx,
      };
      noexp[pout] = 1.0;
      noexp[pin] = -1.0;
      std::ignore = lp.add_row(std::move(noexp).greater_equal(0.0));
    }

    // Fuel column (Saldarriaga) and its Taylor planes.
    std::optional<ColIndex> lc;
    if (model == FuelModel::saldarriaga) {
      // LC = max(0, planes).  With `≥` alone a negative gas value (or bus
      // price, electric drive) would pay for fuel that moves no gas.
      const StationBox box {
          .fmax = fmax,
          .in_low = lp.get_col_lowb(pin),
          .in_high = lp.get_col_uppb(pin),
          .out_low = lp.get_col_lowb(pout),
          .out_high = lp.get_col_uppb(pout),
          .ratio_sq = cr * cr,
          .no_expand = !allow_bypass,
      };
      const bool exact = !is_infinity(fmax, inf_lim)
          && !is_infinity(box.in_high, inf_lim)
          && !is_infinity(box.out_high, inf_lim);
      double fuel_max = fmax;
      double plane_low = -std::numeric_limits<double>::infinity();
      if (exact) {
        double high = 0.0;
        for (const auto& pl : planes) {
          const auto range = plane_range(pl, box);
          high = std::max(high, range.high);
          plane_low = std::max(plane_low, range.low);
        }
        fuel_max = std::min(fmax, high);
      } else {
        warn_once_per_key(
            WarnKey {"GasCompressor:fuel_not_exact", uid()},
            "GasCompressor '{}': fmax or the maximum pressure of a node is "
            "unbounded, so the fuel is only bounded below: at a negative "
            "price it can exceed the fuel of its flow.  Set fmax and "
            "GasNode.pmax (first at stage={} block={}).  Logged once per "
            "element.",
            cs.name,
            stage_uid,
            buid);
      }
      // One plane that never drops below 0 is an equality: no binary.
      const bool equality = exact && planes.size() == 1 && plane_low >= 0.0;
      const bool pick = exact && !equality && fuel_max > 0.0;

      lc = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = fuel_max,
          .cost = CostHelper::block_ecost(scenario, stage, block, fuel_vom),
          .class_name = cname,
          .variable_name = FuelName,
          .variable_uid = uid(),
          .context = ctx,
      });
      fuel_cols[buid] = *lc;
      if (!electric) {
        lp.row_at(bal_in.at(buid))[*lc] = -1.0;
      }
      // off:  LC ≤ LC_max Σ_j z_j ;  pick: Σ_j z_j ≤ 1
      SparseRow off {
          .class_name = cname,
          .constraint_name = FuelOffName,
          .variable_uid = uid(),
          .context = ctx,
      };
      off[*lc] = 1.0;
      SparseRow one {
          .class_name = cname,
          .constraint_name = FuelPickName,
          .variable_uid = uid(),
          .context = ctx,
      };
      for (const auto& [j, pl] : gtopt::compat::enumerate(planes)) {
        const auto plane_ctx = make_block_context(
            scen_uid, stage_uid, buid, static_cast<int>(j) + 1);
        SparseRow plane {
            .class_name = cname,
            .constraint_name = FuelPlaneName,
            .variable_uid = uid(),
            .context = plane_ctx,
        };
        plane[*lc] = 1.0;
        plane[f] = -pl.c_psi;
        plane[pout] = -pl.c_pi;
        plane[pin] = pl.c_pi * pl.r0;
        if (equality) {
          std::ignore = lp.add_row(std::move(plane).equal(0.0));
          continue;
        }
        if (pick) {
          // cap: LC ≤ plane_j + M_j (1 − z_j); with z_j = 0 the fuel is
          // at most LC_max (another plane) or 0 (a single plane).
          const auto group = static_cast<GroupUid>(
              (static_cast<std::size_t>(block_pos) * planes.size())
              + static_cast<std::size_t>(j));
          const std::array<BlockUid, 1> pick_blocks {buid};
          const auto zcol =
              sc.add_integer_col(lp,
                                 IntegerVariable::key(scenario,
                                                      stage,
                                                      Element::class_name,
                                                      uid(),
                                                      FuelActiveName,
                                                      IntegerScope::Group,
                                                      group),
                                 SparseCol {
                                     .lowb = 0.0,
                                     .uppb = 1.0,
                                     .cost = 0.0,
                                     .pin_scale = true,
                                     .class_name = cname,
                                     .variable_name = FuelActiveName,
                                     .variable_uid = uid(),
                                     .context = plane_ctx,
                                 },
                                 fuel_domain,
                                 IntegerScope::Group,
                                 group,
                                 std::span<const BlockUid> {pick_blocks});
          const double off_max = planes.size() > 1 ? fuel_max : 0.0;
          const double big_m =
              std::max(0.0, off_max - plane_range(pl, box).low);
          auto cap = plane;
          cap.constraint_name = FuelCapName;
          cap[zcol] = big_m;
          std::ignore = lp.add_row(std::move(cap).less_equal(big_m));
          off[zcol] = -fuel_max;
          one[zcol] = 1.0;
        }
        std::ignore = lp.add_row(std::move(plane).greater_equal(0.0));
      }
      if (pick) {
        std::ignore = lp.add_row(std::move(off).less_equal(0.0));
        if (planes.size() > 1) {
          std::ignore = lp.add_row(std::move(one).less_equal(1.0));
        }
      }
    }

    if (electric) {
      const auto pw = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = cs.power_max.value_or(LinearProblem::DblMax),
          .class_name = cname,
          .variable_name = PowerName,
          .variable_uid = uid(),
          .context = ctx,
      });
      pcols[buid] = pw;
      if (bus_rows != nullptr) {
        lp.row_at(bus_rows->at(buid))[pw] = -1.0;
      } else {
        // Fail-closed coupler (R2): with the motor bus inactive there is
        // no electricity to draw — pin the motor power at 0 (the motor
        // row then forbids any compression work) instead of letting the
        // station run on free power.
        lp.col_at(pw).uppb = 0.0;
      }
      // motor: power − κ · LC = 0  (LC = fuel column or γ_ff Ψ)
      SparseRow motor {
          .class_name = cname,
          .constraint_name = MotorName,
          .variable_uid = uid(),
          .context = ctx,
      };
      motor[pw] = 1.0;
      if (lc) {
        motor[*lc] = -kap;
      } else {
        motor[f] = -kap * gamma_ff;
      }
      std::ignore = lp.add_row(std::move(motor).equal(0.0));
    }
  }

  flow_cols_[st_key] = std::move(fcols);
  ratio_rows_[st_key] = std::move(rrows);
  pi_in_cols_[st_key] = std::move(pin_holder);
  pi_out_cols_[st_key] = std::move(pout_holder);
  sc.add_ampl_variable(
      ampl_name, uid(), FlowName, scenario, stage, flow_cols_.at(st_key));
  if (!fuel_cols.empty()) {
    fuel_cols_[st_key] = std::move(fuel_cols);
    sc.add_ampl_variable(
        ampl_name, uid(), FuelName, scenario, stage, fuel_cols_.at(st_key));
  }
  if (!pcols.empty()) {
    power_cols_[st_key] = std::move(pcols);
    sc.add_ampl_variable(
        ampl_name, uid(), PowerName, scenario, stage, power_cols_.at(st_key));
  }
  return true;
}

bool GasCompressorLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  out.add_col_sol(cname, FlowName, pid, flow_cols_);
  if (gas_compressor().vom_cost) {
    // The column that carries the maintenance cost.
    if (fuel_cols_.empty()) {
      out.add_col_cost(cname, FlowName, pid, flow_cols_);
    } else {
      out.add_col_cost(cname, FuelName, pid, fuel_cols_);
    }
  }
  out.add_row_dual(cname, RatioName, pid, ratio_rows_);
  if (!power_cols_.empty()) {
    out.add_col_sol(cname, PowerName, pid, power_cols_);
  }
  if (!out.emit_solution(cname)) {
    return true;
  }

  const auto model = fuel_model();
  const double gamma_ff =
      model == FuelModel::fixed_fraction ? fixed_fraction() : 0.0;

  // Fuel [km³/h] (Saldarriaga column or γ_ff Ψ) and achieved ratio
  // β = √(π_out / π_in).
  STBIndexHolder<double> fuel;
  STBIndexHolder<double> ratio;
  map_reserve_all(flow_cols_.size(), fuel, ratio);
  for (const auto& [st_key, fcols] : flow_cols_) {
    const auto lc_it = fuel_cols_.find(st_key);
    const auto& pins = pi_in_cols_.at(st_key);
    const auto& pouts = pi_out_cols_.at(st_key);
    BIndexHolder<double> fv;
    BIndexHolder<double> rv;
    map_reserve(fv, fcols.size());
    map_reserve(rv, fcols.size());
    for (const auto& [buid, fcol] : fcols) {
      double lc = gamma_ff * out.primal(fcol);
      if (lc_it != fuel_cols_.end()) {
        lc = out.primal(lc_it->second.at(buid));
      }
      fv[buid] = std::max(0.0, lc);
      const double pi_in = out.primal(pins.at(buid));
      const double pi_out = out.primal(pouts.at(buid));
      rv[buid] = pi_in > 0.0 ? std::sqrt(std::max(0.0, pi_out / pi_in)) : 0.0;
    }
    fuel[st_key] = std::move(fv);
    ratio[st_key] = std::move(rv);
  }
  out.add_col_sol_values(cname, FuelName, pid, fuel);
  out.add_col_sol_values(cname, RatioName, pid, ratio);
  return true;
}

}  // namespace gtopt
