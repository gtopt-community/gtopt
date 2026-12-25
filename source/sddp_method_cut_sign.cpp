/**
 * @file      sddp_method_cut_sign.cpp
 * @brief     SDDPMethod hook of the cut sign check (`cut_sign_check`)
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * After each backward pass the optimality cuts it stored (the tail
 * `[cuts_before, size)` of every scene's cut store) are classified by
 * `CutSignReport` (sddp_cut_sign_check.hpp, which documents the sign
 * convention).  One WARN line per iteration lists the states with a
 * positive future-cost slope; one INFO line when every slope is <= 0.
 * A positive slope within the state's own spill / forfeit cost is
 * "spill-cost bound (expected)", logged at INFO apart from the WARN list.
 * The totals of the solve (one cascade level, or the run) are logged by
 * `log_cut_sign_summary` after the iteration loop.  Under
 * `max_async_spread > 0` the scenes keep appending cuts while an
 * iteration is aggregated, so the check runs once at the end of
 * `solve_async` over the whole store (`run_cut_sign_check_whole_store`).
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <gtopt/logging.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/sddp_cut_sign_check.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

/// α column of a stored optimality cut: its `pivot_col` when the row
/// carries it, else the row's only column that is not a state column
/// (`unknown_index` when there is none or several: the row is skipped).
[[nodiscard]] ColIndex cut_sign_alpha_col(
    const StoredCut& cut, const std::unordered_set<ColIndex>& state_cols)
{
  const auto has_col = [&cut](ColIndex c)
  {
    return std::ranges::any_of(cut.coefficients,
                               [c](const auto& kv) { return kv.first == c; });
  };
  if (cut.pivot_col != ColIndex {unknown_index} && has_col(cut.pivot_col)) {
    return cut.pivot_col;
  }
  ColIndex found {unknown_index};
  int n_found = 0;
  for (const auto& [col, coeff] : cut.coefficients) {
    if (!state_cols.contains(col)) {
      found = col;
      ++n_found;
    }
  }
  return n_found == 1 ? found : ColIndex {unknown_index};
}

}  // namespace

CutSignReport SDDPMethod::collect_cut_sign_report(bool since_backward) const
{
  const auto& sim = planning_lp().simulation();
  const auto& sys = planning_lp().planning().system;

  // VolumeRight up-counters (`reset_value`): reported like every other
  // state, but labelled so the reader can tell them from a stock.  Their
  // `forfeit` column is free, so their spill-cost bound is 0.
  std::unordered_map<Uid, bool> right_up_counter;
  for (const auto& vr : sys.volume_right_array) {
    right_up_counter[vr.uid] = vr.reset_value.has_value();
  }
  // Reservoir spill-cost bound [USD per state unit]: the drain's
  // `spillway_cost` [USD/((m3/s)·h)] plus the spill O&M per spilled flow,
  // over `flow_conversion_rate` [state unit per (m3/s)·h].
  // With one spill flow per stage, a full reservoir releases a unit within
  // the first block only by spilling the same flow in all of them: the
  // price of that unit is stage hours / first block hours times higher.
  const auto uniform_factor = [&](const SpillOmRef& ref)
  {
    const auto profile =
        planning_lp().options().reservoir_spill_profile(ref.profile);
    double factor = 1.0;
    for (const auto& phase : sim.phases()) {
      for (const auto& stage : phase.stages()) {
        if (stage.blocks().empty() || !spill_is_uniform(profile, stage, ref)) {
          continue;
        }
        const double first = stage.blocks().front().duration();
        if (first > 0.0) {
          factor = std::max(factor, stage.duration() / first);
        }
      }
    }
    return factor;
  };
  const double global_spill_om = planning_lp().options().spill_om_cost();
  std::unordered_map<Uid, double> reservoir_bound;
  for (const auto& rsv : sys.reservoir_array) {
    const double fcr = rsv.flow_conversion_rate.value_or(
        Reservoir::default_flow_conversion_rate);
    const auto ref = SpillOmRef::from(rsv);
    const double flow_cost = (rsv.spillway_cost.value_or(0.0)
                              + spill_om_flow_cost(ref, global_spill_om))
        * uniform_factor(ref);
    reservoir_bound[rsv.uid] =
        (fcr > 0.0 && flow_cost > 0.0) ? flow_cost / fcr : 0.0;
  }

  // Phase uid → phase index (stored cuts carry the phase uid).
  std::unordered_map<int, PhaseIndex> phase_of_uid;
  const auto num_phases = sim.phase_count();
  for (const auto pi : iota_range<PhaseIndex>(0, num_phases)) {
    phase_of_uid.emplace(static_cast<int>(sim.phases()[pi].uid()), pi);
  }

  CutSignReport report;
  const auto num_scenes = sim.scene_count();
  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    const auto& store = m_cut_store_.at(scene_index);
    const auto& cuts = store.cuts();
    const auto first =
        since_backward ? std::min(store.cuts_before(), cuts.size()) : 0;
    if (first == cuts.size()) {
      continue;
    }
    const double prob = sim.scenes()[scene_index].probability_factor();
    const auto& states = m_scene_phase_states_[scene_index];

    // Column maps built lazily, once per (scene, phase): the volume-like
    // state columns, and every state column (to find the α column of a
    // row without `pivot_col`, e.g. an expected aperture cut: its one
    // non-state column).
    struct PhaseColumns
    {
      CutSignReport::ColumnMap volume;
      std::unordered_set<ColIndex> states;
    };
    std::unordered_map<int, PhaseColumns> columns_of_phase;
    for (std::size_t k = first; k < cuts.size(); ++k) {
      const auto& cut = cuts[k];
      if (cut.type != CutType::Optimality) {
        continue;
      }
      const int puid = static_cast<int>(cut.phase_uid);
      const auto pit = phase_of_uid.find(puid);
      if (pit == phase_of_uid.end()) {
        continue;
      }
      auto [cit, inserted] = columns_of_phase.try_emplace(puid);
      if (inserted && static_cast<std::size_t>(pit->second) < states.size()) {
        for (const auto& link : states[pit->second].outgoing_links) {
          cit->second.states.insert(link.source_col);
          if (!cut_sign_volume_like(link.col_name)) {
            continue;
          }
          const std::string_view cls {link.class_name};
          std::string purpose {cut_sign_state_purpose(cls)};
          double bound = 0.0;
          if (cls == "VolumeRight") {
            if (const auto rit = right_up_counter.find(link.uid);
                rit != right_up_counter.end() && rit->second)
            {
              purpose = "up-counter (reset_value)";
            }
          } else if (cls == "Reservoir") {
            if (const auto bit = reservoir_bound.find(link.uid);
                bit != reservoir_bound.end())
            {
              bound = bit->second;
            }
          }
          const auto idx = report.add_state(CutSignState {
              .class_name = std::string {cls},
              .name = link.name.empty() ? std::format("uid{}", link.uid)
                                        : std::string {link.name},
              .attribute = std::string {link.col_name},
              .unit = std::string {cut_sign_state_unit(cls)},
              .purpose = std::move(purpose),
              .expected_bound = bound,
          });
          cit->second.volume.emplace(link.source_col, idx);
        }
      }
      report.add_cut(cut.coefficients,
                     cut_sign_alpha_col(cut, cit->second.states),
                     cit->second.volume,
                     prob);
    }
  }
  return report;
}

namespace
{

/// WARN for offences, INFO for the expected (spill-cost bound) slopes,
/// INFO summary when clean.
void log_cut_sign_report(const CutSignReport& report, std::string_view tag)
{
  if (report.clean()) {
    SPDLOG_INFO("SDDP cut sign check [{}]: {}",
                tag,
                report.describe(kCutSignTopStates));
  } else {
    SPDLOG_WARN("SDDP cut sign check [{}]: {}",
                tag,
                report.describe(kCutSignTopStates));
  }
  if (report.coefficients_expected() > 0) {
    SPDLOG_INFO("SDDP cut sign check [{}]: {}",
                tag,
                report.describe_expected(kCutSignTopStates));
  }
}

}  // namespace

void SDDPMethod::run_cut_sign_check(SDDPIterationResult& ir,
                                    IterationIndex iteration_index)
{
  if (!m_options_.cut_sign_check) {
    return;
  }
  const auto report = collect_cut_sign_report(/*since_backward=*/true);
  ir.cut_sign_checked = static_cast<int>(report.cuts_checked());
  ir.cut_sign_flagged = static_cast<int>(report.cuts_flagged());
  if (report.cuts_checked() == 0 && report.cuts_skipped() == 0) {
    return;
  }
  log_cut_sign_report(report,
                      std::format("i{}", gtopt::uid_of(iteration_index)));
  m_cut_sign_total_.merge(report);
}

void SDDPMethod::run_cut_sign_check_whole_store()
{
  if (!m_options_.cut_sign_check) {
    return;
  }
  m_cut_sign_total_ = collect_cut_sign_report(/*since_backward=*/false);
  if (m_cut_sign_total_.cuts_checked() == 0
      && m_cut_sign_total_.cuts_skipped() == 0)
  {
    return;
  }
  log_cut_sign_report(m_cut_sign_total_,
                      "solve, async: once at the end over the whole cut "
                      "store, not per iteration");
}

void SDDPMethod::log_cut_sign_summary() const
{
  if (!m_options_.cut_sign_check) {
    return;
  }
  const auto& total = m_cut_sign_total_;
  if (total.cuts_checked() == 0 && total.cuts_skipped() == 0) {
    return;
  }
  log_cut_sign_report(total, "solve");
}

}  // namespace gtopt
