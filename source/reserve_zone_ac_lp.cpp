/**
 * @file      reserve_zone_ac_lp.cpp
 * @brief     Reactive and fault-level requirements of a ReserveZone
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per (scenario, stage, block) and quantity q ∈ {reactive,
 * reactive_absorb, fault_level} with a requirement Q (`reactive_req`,
 * `reactive_absorb_req`, `fault_level_req` / `scr_min`), the row of the
 * fixed active requirement (reserve_zone_lp.cpp):
 *
 *   Σ_k w_k·q_k − served ≥ min(Q, 0),  0 ≤ served ≤ max(Q, 0)  (priced)
 *   Σ_k w_k·q_k ≥ Q                                             (hard)
 *
 * The provisions (ReserveProvisionLP::add_ac_to_lp) stamp w_k·q_k.
 * Fault level: Q = fault_level_req + scr_min·Σ_{fixed IBR} capacity − S0,
 * and every expandable IBR adds −scr_min·capainst to the row.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <stdexcept>
#include <string>
#include <tuple>

#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

void ReserveZoneLP::init_ac(const InputContext& ic)
{
  auto& rz = reserve_zone();
  const auto sched = [&](OptTBRealFieldSched& f)
  { return OptTBRealSched {ic, Element::class_name, id(), std::move(f)}; };
  auto& qr = ac_[static_cast<std::size_t>(AcQuantity::reactive)];
  auto& qa = ac_[static_cast<std::size_t>(AcQuantity::reactive_absorb)];
  auto& fl = ac_[static_cast<std::size_t>(AcQuantity::fault_level)];
  // the shortage cost is shared by both reactive directions
  OptTBRealFieldSched qcost = rz.reactive_cost;
  qr.req = sched(rz.reactive_req);
  qr.cost = sched(rz.reactive_cost);
  qa.req = sched(rz.reactive_absorb_req);
  qa.cost = sched(qcost);
  // fault level: a row whenever fault_level_req or scr_min is set
  if (!rz.fault_level_req && rz.scr_min) {
    rz.fault_level_req = OptTBRealFieldSched {0.0};
  }
  fl.req = sched(rz.fault_level_req);
  fl.cost = sched(rz.fault_level_cost);
  scr_min_ = sched(rz.scr_min);
  fault_level_base_sched_ = sched(rz.fault_level_base);
  for (const auto& sid : rz.ibr_generators) {
    ibr_indexes_.push_back(ic.element_index(GeneratorLPSId {sid}));
  }
  const auto kind = rz.reactive_kind.value_or("static");
  if (kind != "static" && kind != "dynamic") {
    throw std::invalid_argument(
        std::format("ReserveZone '{}': unknown reactive_kind '{}' (expected "
                    "'static' or 'dynamic')",
                    rz.name,
                    kind));
  }
  dynamic_reactive_ = kind == "dynamic";
  auto_calibrate_ = rz.auto_calibrate.value_or(false);
}

bool ReserveZoneLP::add_ac_requirements(const SystemContext& sc,
                                        const ScenarioLP& scenario,
                                        const StageLP& stage,
                                        LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto suid = stage.uid();
  for (const auto q : ac_quantities) {
    auto& rr = ac_[static_cast<std::size_t>(q)];
    if (!rr.req.has_value()) {
      continue;
    }
    const auto rname = AcRequirementNames[static_cast<std::size_t>(q)];
    const bool fault = q == AcQuantity::fault_level;
    BIndexHolder<ColIndex> cols;
    BIndexHolder<RowIndex> rows;
    BIndexHolder<double> values;
    BIndexHolder<double> ecosts;
    BIndexHolder<double> fixed;
    BIndexHolder<double> base;
    const auto nblocks = stage.blocks().size();
    map_reserve_all(nblocks, cols, rows, values, ecosts);
    if (fault) {
      map_reserve_all(nblocks, fixed, base);
    }
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      const auto breq = rr.req.optval(suid, buid);
      if (!breq) {
        continue;
      }
      double eff = *breq;
      const auto ctx = make_block_context(scenario.uid(), suid, buid);
      SparseRow row {
          .class_name = cname,
          .constraint_name = rname,
          .variable_uid = uid(),
          .context = ctx,
      };
      if (fault) {
        // SCR term over the zone's inverter-based resources
        const double scr = scr_min_.optval(suid, buid).value_or(0.0);
        if (scr != 0.0) {
          for (const auto& gi : ibr_indexes_) {
            const auto& gen = sc.element(gi);
            if (!gen.is_active(stage)) {
              continue;
            }
            const auto [cap, ccol] = gen.capacity_and_col(stage, lp);
            if (ccol) {
              row[*ccol] = -scr;
              continue;
            }
            double c = cap.value_or(0.0);
            if (!cap) {
              const auto& gcols = gen.lookup_generation_cols(scenario, stage);
              if (const auto it = gcols.find(buid); it != gcols.end()) {
                c = lp.get_col_uppb(it->second);
              }
            }
            // no pmax: the column holds the solver's infinity, not a size
            if (std::isfinite(c)
                && !is_infinity(c,
                                std::min(lp.infinity(), LinearProblem::DblMax)))
            {
              eff += scr * c;
            }
          }
        }
        fixed[buid] = eff;
        const double s0 =
            fault_level_base_sched_.optval(suid, buid).value_or(0.0);
        base[buid] = s0;
        eff -= s0;
      }
      const auto bcost = sc.reserve_shortage_cost(stage, block, rr.cost);
      if (bcost) {
        const double ecost =
            CostHelper::block_ecost(scenario, stage, block, *bcost);
        lp.add_obj_constant(ecost * std::max(eff, 0.0));
        const auto scol = lp.add_col({
            .lowb = 0.0,
            .uppb = std::max(eff, 0.0),
            .cost = -ecost,
            .class_name = cname,
            .variable_name = rname,
            .variable_uid = uid(),
            .context = ctx,
        });
        cols[buid] = scol;
        ecosts[buid] = ecost;
        row[scol] = -1.0;
        row.greater_equal(std::min(eff, 0.0));
      } else {
        row.greater_equal(eff);
      }
      rows[buid] = lp.add_row(std::move(row));
      values[buid] = eff;
    }
    if (!rows.empty()) {
      rr.rows[st_key] = std::move(rows);
      rr.value[st_key] = std::move(values);
      if (!cols.empty()) {
        rr.served_cols[st_key] = std::move(cols);
        rr.ecost[st_key] = std::move(ecosts);
      }
      if (fault) {
        fl_fixed_[st_key] = std::move(fixed);
        fl_base_[st_key] = std::move(base);
      }
    }
  }
  return true;
}

std::optional<double> ReserveZoneLP::ac_requirement(AcQuantity q,
                                                    ScenarioUid su,
                                                    StageUid tu,
                                                    BlockUid bu) const
{
  const auto& v = ac_[static_cast<std::size_t>(q)].value;
  const auto it = v.find({su, tu});
  if (it == v.end()) {
    return std::nullopt;
  }
  const auto bit = it->second.find(bu);
  if (bit == it->second.end()) {
    return std::nullopt;
  }
  return bit->second;
}

void ReserveZoneLP::set_ac_requirement(LinearInterface& li,
                                       AcQuantity q,
                                       ScenarioUid su,
                                       StageUid tu,
                                       BlockUid bu,
                                       double value) const
{
  const auto& rr = ac_[static_cast<std::size_t>(q)];
  const auto rit = rr.rows.find({su, tu});
  if (rit == rr.rows.end()) {
    return;
  }
  const auto row_it = rit->second.find(bu);
  if (row_it == rit->second.end()) {
    return;
  }
  auto& old = rr.value[{su, tu}][bu];
  const auto cit = rr.served_cols.find({su, tu});
  const bool priced = cit != rr.served_cols.end() && cit->second.contains(bu);
  if (priced) {
    const auto col = cit->second.at(bu);
    const double ecost = rr.ecost.at({su, tu}).at(bu);
    li.set_col_upp(col, std::max(value, 0.0));
    li.set_row_low(row_it->second, std::min(value, 0.0));
    li.add_obj_constant(ecost * (std::max(value, 0.0) - std::max(old, 0.0)));
  } else {
    li.set_row_low(row_it->second, value);
  }
  old = value;
}

std::pair<double, bool> ReserveZoneLP::fault_level_base(ScenarioUid su,
                                                        StageUid tu,
                                                        BlockUid bu) const
{
  const bool user = fault_level_base_sched_.has_value()
      && fault_level_base_sched_.optval(tu, bu).has_value();
  const auto it = fl_base_.find({su, tu});
  if (it == fl_base_.end() || !it->second.contains(bu)) {
    return {0.0, user};
  }
  return {it->second.at(bu), user};
}

void ReserveZoneLP::set_fault_level_base(LinearInterface& li,
                                         ScenarioUid su,
                                         StageUid tu,
                                         BlockUid bu,
                                         double s0) const
{
  const auto fit = fl_fixed_.find({su, tu});
  if (fit == fl_fixed_.end() || !fit->second.contains(bu)) {
    return;
  }
  fl_base_[{su, tu}][bu] = s0;
  set_ac_requirement(
      li, AcQuantity::fault_level, su, tu, bu, fit->second.at(bu) - s0);
}

void ReserveZoneLP::add_ac_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  for (const auto q : ac_quantities) {
    const auto& rr = ac_[static_cast<std::size_t>(q)];
    const auto name = AcRequirementNames[static_cast<std::size_t>(q)];
    if (!rr.served_cols.empty()) {
      out.add_col_sol(cname, name, pid, rr.served_cols);
      out.add_col_cost(cname, name, pid, rr.served_cols);
    }
    if (!rr.rows.empty()) {
      out.add_row_dual(cname, name, pid, rr.rows);
    }
  }
}

}  // namespace gtopt
