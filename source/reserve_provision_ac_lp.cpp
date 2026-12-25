/**
 * @file      reserve_provision_ac_lp.cpp
 * @brief     Reactive and fault-level provision of a ReserveProvision
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One column q ≥ 0 per (provision, block) and quantity (reactive
 * injection `qprovision`, absorption `qaprovision`, fault level
 * `flprovision`) whenever one of the provision's zones has a row of that
 * quantity; the column enters every such zone row with its factor w.
 *
 * Capability (S = `reactive_max` / `reactive_absorb_max` /
 * `fault_level_max`, defaults from the Generator's qmax / qmin / smax /
 * capacity):
 *  - committed generator:   q − S·u ≤ 0            (CommitmentLP gate)
 *  - expandable generator:  q − κ·capainst ≤ 0     (κ = |q-limit|/capmax
 *                           with Generator.qmax/qmin and capmax, else 1:
 *                           a condenser is a pmax-0 generator in MVA)
 *  - uncommitted, pmin > 0: p − (pmin/S)·q ≥ 0     (online share, the
 *                           InertiaProvision device)
 *  - otherwise:             0 ≤ q ≤ S
 *  - capacitor bank:        q ≤ vmin²·capacity, or q − vmin²·capainst ≤ 0
 *                           (static reactive only: never in a `dynamic`
 *                           zone, never fault level; a reactor, q_step <
 *                           0, provides absorption)
 */

#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>
#include <tuple>

#include <gtopt/commitment_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{
[[nodiscard]] bool finite_bound(double v) noexcept
{
  return std::isfinite(v) && std::abs(v) < LinearProblem::DblMax / 2
      && v < 1e19;
}
}  // namespace

void ReserveProvisionLP::init_ac(const InputContext& ic)
{
  auto& rp = reserve_provision();
  const auto sched = [&](OptTBRealFieldSched& f)
  { return OptTBRealSched {ic, Element::class_name, id(), std::move(f)}; };
  auto& qr = ac_[static_cast<std::size_t>(AcQuantity::reactive)];
  auto& qa = ac_[static_cast<std::size_t>(AcQuantity::reactive_absorb)];
  auto& fl = ac_[static_cast<std::size_t>(AcQuantity::fault_level)];
  OptTBRealFieldSched qfactor = rp.reactive_factor;
  OptTBRealFieldSched qcost = rp.reactive_cost;
  qr.max = sched(rp.reactive_max);
  qr.factor = sched(rp.reactive_factor);
  qr.cost = sched(rp.reactive_cost);
  qa.max = sched(rp.reactive_absorb_max);
  qa.factor = sched(qfactor);
  qa.cost = sched(qcost);
  fl.max = sched(rp.fault_level_max);
  fl.factor = sched(rp.fault_level_factor);
  fl.cost = sched(rp.fault_level_cost);
  has_generator_ = rp.generator.has_value();
  has_demand_ = rp.demand.has_value();
  battery_source_ = rp.battery.has_value();
  if (has_demand_) {
    if (has_generator_ || rp.capacitor || rp.battery) {
      throw std::invalid_argument(
          std::format("ReserveProvision '{}': demand cannot be combined with "
                      "generator, battery or capacitor",
                      rp.name));
    }
    demand_index_ = ic.element_index(DemandLPSId {*rp.demand});
    return;
  }
  if (rp.capacitor) {
    if (has_generator_) {
      throw std::invalid_argument(
          std::format("ReserveProvision '{}': set either generator / "
                      "battery or capacitor, not both",
                      rp.name));
    }
    capacitor_index_ = ic.element_index(CapacitorLPSId {*rp.capacitor});
  } else if (!has_generator_) {
    throw std::invalid_argument(std::format(
        "ReserveProvision '{}': needs a generator, battery or capacitor",
        rp.name));
  }
  const double xdpp = rp.xdpp.value_or(0.2);
  if (!(xdpp > 0.0)) {
    throw std::invalid_argument(std::format(
        "ReserveProvision '{}': xdpp must be > 0 (got {})", rp.name, xdpp));
  }
  fault_source_factor_ = battery_source_ ? 1.5 : 1.0 / xdpp;
}

bool ReserveProvisionLP::add_ac_to_lp(const SystemContext& sc,
                                      const ScenarioLP& scenario,
                                      const StageLP& stage,
                                      LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto suid = stage.uid();
  const auto st_key = std::tuple {scenario.uid(), suid};

  // zones with rows of some AC quantity (cheap exit for active-only
  // provisions: nothing is built, the LP is unchanged)
  bool any = false;
  for (const auto& zi : reserve_zone_indexes) {
    const auto& rz = sc.element(zi);
    for (const auto q : ac_quantities) {
      any = any || (rz.has_ac_requirement(q) && rz.is_active(stage));
    }
  }
  if (!any) {
    return true;
  }

  const GeneratorLP* gen = nullptr;
  const CapacitorLP* cap = nullptr;
  if (has_generator_) {
    gen = &sc.element(generator_index);
    if (!gen->is_active(stage)) {
      return true;
    }
  } else if (capacitor_index_) {
    cap = &sc.element(*capacitor_index_);
    if (!cap->is_active(stage)) {
      return true;
    }
  } else {
    return true;
  }

  static const Generator no_generator {};
  static const BIndexHolder<ColIndex> no_cols {};
  const auto& g = gen != nullptr ? gen->generator() : no_generator;
  std::optional<double> gcap;
  std::optional<ColIndex> kcol;
  double kappa_cap = 1.0;  // capacitor: vmin² of its bus
  double cap_step = 1.0;
  if (gen != nullptr) {
    std::tie(gcap, kcol) = gen->capacity_and_col(stage, lp);
  } else {
    std::tie(gcap, kcol) = cap->capacity_and_col(stage, lp);
    const auto& bus = sc.element<BusLP>(cap->bus_sid());
    const double vmin = bus.bus().vmin_pu.value_or(1.0);
    kappa_cap = vmin * vmin;
    cap_step = cap->capacitor().q_step.value_or(1.0);
  }
  const auto* commitment = gen != nullptr
      ? find_unit_commitment(sc, generator_index, stage)
      : nullptr;
  const auto& gcols =
      gen != nullptr ? gen->lookup_generation_cols(scenario, stage) : no_cols;
  const double capmax = [&]
  {
    if (gen == nullptr || !kcol) {
      return 0.0;
    }
    const double u = lp.get_col_uppb(*kcol);
    return finite_bound(u) ? u : 0.0;
  }();

  for (const auto q : ac_quantities) {
    auto& ap = ac_[static_cast<std::size_t>(q)];
    const bool fault = q == AcQuantity::fault_level;
    const bool absorb = q == AcQuantity::reactive_absorb;
    if (cap != nullptr && (fault || (absorb != (cap_step < 0.0)))) {
      continue;  // a bank: static reactive in its own direction only
    }
    BIndexHolder<ColIndex> cols;
    BIndexHolder<AcProvision::Fixed> fixed;
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      std::vector<RowIndex> rows;
      for (const auto& zi : reserve_zone_indexes) {
        const auto& rz = sc.element(zi);
        if (!rz.is_active(stage) || (cap != nullptr && rz.dynamic_reactive())) {
          continue;
        }
        if (const auto row = rz.lookup_ac_row(q, scenario, stage, buid)) {
          rows.push_back(*row);
        }
      }
      if (rows.empty()) {
        continue;
      }
      const double w = ap.factor.optval(suid, buid)
                           .value_or(fault ? fault_source_factor_ : 1.0);
      if (!(w > 0.0)) {
        continue;
      }
      // capability S and the capacity multiplier κ
      double smax = std::numeric_limits<double>::infinity();
      double kappa = 1.0;
      if (const auto m = ap.max.optval(suid, buid)) {
        smax = *m;
      } else if (cap != nullptr) {
        smax = kcol ? smax : kappa_cap * gcap.value_or(0.0);
      } else {
        const auto gcol_it = gcols.find(buid);
        const double pmax_col =
            gcol_it != gcols.end() ? lp.get_col_uppb(gcol_it->second) : 0.0;
        auto qlim = g.qmax;
        if (absorb && g.qmin) {
          qlim = std::abs(*g.qmin);
        }
        if (!fault && qlim) {
          smax = *qlim;
        } else if (g.smax) {
          smax = *g.smax;
        } else if (gcap && finite_bound(*gcap) && !kcol) {
          smax = *gcap;
        } else if (!kcol && finite_bound(pmax_col)) {
          smax = pmax_col;
        }
        if (!fault && qlim && capmax > 0.0) {
          kappa = *qlim / capmax;
        }
      }
      if (cap != nullptr) {
        kappa = kappa_cap;
      }
      if (!kcol && (smax <= 0.0 || !finite_bound(smax))) {
        continue;  // no finite capability
      }
      const auto ctx = make_block_context(scenario.uid(), suid, buid);
      const double bcost = ap.cost.optval(suid, buid).value_or(0.0);
      const auto col = lp.add_col({
          .lowb = 0.0,
          .uppb = finite_bound(smax) ? smax : lp.infinity(),
          .cost = CostHelper::block_ecost(scenario, stage, block, bcost),
          .class_name = cname,
          .variable_name = AcProvisionNames[static_cast<std::size_t>(q)],
          .variable_uid = uid(),
          .context = ctx,
      });
      cols[buid] = col;
      for (const auto row : rows) {
        lp.set_coeff(row, col, w);
      }
      if (fault) {
        double rating = capmax > 0.0 ? capmax : 0.0;
        if (finite_bound(smax)) {
          rating = smax;
        }
        fl_rating_[suid][buid] = rating;
      }
      const bool limited = kcol.has_value() || commitment != nullptr;
      AcProvision::Fixed fx {.smax = smax};
      if (kcol) {
        auto crow = SparseRow {
            .class_name = cname,
            .constraint_name = AcCapacityName,
            .variable_uid = uid(),
            .context = make_block_context(
                scenario.uid(), suid, buid, static_cast<int>(q)),
        };
        crow[col] = 1.0;
        crow[*kcol] = -kappa;
        ac_rows_[st_key][buid] = lp.add_row(std::move(crow.less_equal(0.0)));
      } else if (gen != nullptr && commitment == nullptr && gcols.contains(buid)
                 && finite_bound(smax))
      {
        // online share without a status column: q ≤ (S/pmin)·p
        const double pmin = committed_pmin(nullptr, *gen, suid, buid);
        if (pmin > 0.0) {
          auto orow = SparseRow {
              .class_name = cname,
              .constraint_name = AcOnlineName,
              .variable_uid = uid(),
              .context = make_block_context(
                  scenario.uid(), suid, buid, static_cast<int>(q)),
          };
          orow[gcols.at(buid)] = 1.0;
          orow[col] = -pmin / smax;
          std::ignore = lp.add_row(std::move(orow.greater_equal(0.0)));
          fx.pcol = gcols.at(buid);
          fx.pmin = pmin;
        }
      }
      if (!limited && finite_bound(smax)) {
        fixed[buid] = fx;
      }
    }
    if (!cols.empty()) {
      ap.cols[st_key] = std::move(cols);
    }
    if (!fixed.empty()) {
      ap.fixed[st_key] = std::move(fixed);
    }
  }
  return true;
}

void ReserveProvisionLP::gate_ac_by_status(const ScenarioLP& scenario,
                                           const StageLP& stage,
                                           BlockUid buid,
                                           ColIndex ucol,
                                           LinearProblem& lp) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  for (const auto q : ac_quantities) {
    const auto col = lookup_ac_col(q, scenario, stage, buid);
    if (!col) {
      continue;
    }
    const double cap = lp.get_col_uppb(*col);
    if (!finite_bound(cap)) {
      continue;  // an expandable unit: bounded by its capacity row
    }
    auto row = SparseRow {
        .class_name = cname,
        .constraint_name = AcCommitName,
        .variable_uid = uid(),
        .context = make_block_context(
            scenario.uid(), stage.uid(), buid, static_cast<int>(q)),
    };
    row[*col] = 1.0;
    row[ucol] = -cap;
    std::ignore = lp.add_row(std::move(row.less_equal(0.0)));
  }
}

void ReserveProvisionLP::add_ac_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  for (const auto q : ac_quantities) {
    const auto& ap = ac_[static_cast<std::size_t>(q)];
    if (!ap.cols.empty()) {
      const auto name = AcProvisionNames[static_cast<std::size_t>(q)];
      out.add_col_sol(cname, name, pid, ap.cols);
      out.add_col_cost(cname, name, pid, ap.cols);
    }
  }
}

}  // namespace gtopt
