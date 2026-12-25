/**
 * @file      sddp_shared_root.cpp
 * @brief     SDDP shared root phase (`sddp_options.shared_root_phase`)
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * When the first phase is deterministic (same data and same initial
 * state in every scene; the tree opens only from phase 1 on) and the
 * cut sharing keeps the phase-0 LPs identical (`multicut`: every scene's
 * LP carries every `varphi_r` and all their cuts; `one_phi`: the same
 * cuts rescaled by p_d / p_s), every scene's phase-0 LP is the same LP up
 * to the probability ratio and a row permutation.  The training forward
 * pass then solves phase 0 once (the leader, scene 0) and the other
 * scenes adopt its solution (`adopt_shared_root_phase`) before their
 * forward tails (phases 1..T-1) are dispatched.
 *
 * Start-up check (`init_shared_root_phase`): the exchangeability
 * comparator (`SddpCutOracle::check_scene_exchangeability`) restricted to
 * phase 0, on each scene's own data, future-cost columns included under
 * `multicut`.  Per-iteration guard (`shared_root_still_valid`): no
 * feasibility cut on phase 0 and the same phase-0 row count in every
 * scene; a failed guard switches the feature off for the rest of the
 * solve.
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/logging.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

void SDDPMethod::init_shared_root_phase()
{
  m_shared_root_enabled_ = false;
  m_shared_root_ratio_.clear();
  m_shared_root_lb_.clear();
  m_shared_root_adoptions_.store(0, std::memory_order_relaxed);
  if (m_options_.shared_root_phase == SharedRootPhase::off) {
    return;
  }

  const auto& sim = planning_lp().simulation();
  const auto num_scenes = static_cast<std::size_t>(sim.scene_count());
  const auto num_phases = static_cast<std::size_t>(sim.phase_count());
  const auto refuse = [](std::string_view why)
  {
    SPDLOG_WARN(
        "SDDP: shared_root_phase = auto: {}; every scene solves phase 0 "
        "(as shared_root_phase = off)",
        why);
  };
  if (num_scenes < 2) {
    SPDLOG_INFO(
        "SDDP: shared_root_phase = auto: a single scene, nothing to share");
    return;
  }
  if (num_phases < 2) {
    refuse("one phase only (phase 0 is the whole problem)");
    return;
  }
  if (m_options_.cut_sharing != CutSharingMode::multicut
      && m_options_.cut_sharing != CutSharingMode::one_phi)
  {
    refuse(std::format(
        "cut_sharing_mode = {} gives each scene its own phase-0 cuts, so the "
        "phase-0 LPs part after the first iteration (needs multicut or "
        "one_phi)",
        enum_name(m_options_.cut_sharing)));
    return;
  }
  // Any forward_sampling_mode: `resampled` / `apertures` never re-draw
  // phase 0 (its forward realization is each scene's own data, compared
  // below); they re-draw phases 1..T-1, which the scenes solve themselves.
  if (m_options_.forward_sampling != ForwardSamplingMode::persistent
      && forward_sampling_draws_phase(PhaseIndex {0}))
  {
    refuse(std::format("forward_sampling_mode = {} re-draws phase 0",
                       enum_name(m_options_.forward_sampling)));
    return;
  }
  if (m_options_.cut_audit_oracle != CutAuditOracleMode::off) {
    refuse("cut_audit_oracle captures every scene's phase-0 forward solve");
    return;
  }
  if (m_options_.max_cuts_per_phase > 0
      || m_options_.cut_filter_mode != CutFilterMode::off)
  {
    refuse(
        "cut pruning / cut filtering decides per scene which phase-0 cuts "
        "stay");
    return;
  }

  if (m_options_.cut_sharing == CutSharingMode::one_phi
      && m_options_.dependent_hydrology_mode
          == DependentHydrologyMode::persistent
      && phase_has_dependent_hydrology(sim.phases()[PhaseIndex {0}]))
  {
    refuse(
        "phase 0 is a dependent-hydrology phase: under one_phi each scene "
        "keeps its own cuts there");
    return;
  }

  // Phase-0 state variables must pair up scene by scene (same elements in
  // the same registry order) for the adoption to copy them.
  const auto p0 = PhaseIndex {0};
  const auto& lead_vars = sim.state_variables(SceneIndex {0}, p0);
  for (const auto si : iota_range<SceneIndex>(1, sim.scene_count())) {
    const auto& vars = sim.state_variables(si, p0);
    const bool same = vars.size() == lead_vars.size()
        && std::ranges::equal(lead_vars,
                              vars,
                              [](const auto& a, const auto& b)
                              {
                                return a.first.stage_uid == b.first.stage_uid
                                    && a.first.uid == b.first.uid
                                    && a.first.col_name == b.first.col_name
                                    && a.first.class_name.full_name()
                                    == b.first.class_name.full_name();
                              });
    if (!same) {
      refuse(std::format(
          "the phase-0 state variables of scene {} do not match scene {}'s",
          uid_of(si),
          uid_of(SceneIndex {0})));
      return;
    }
  }

  const auto masses = scene_probability_masses(sim);
  if (masses.empty() || masses.front() <= 0.0) {
    refuse("the first scene has probability 0");
    return;
  }

  ExchangeabilityCheckOptions check;
  check.max_probe_entries = 5'000'000;
  check.first_phase = 0;
  check.end_phase = 1;
  check.own_data_only = true;
  // `multicut` prices every varphi_r of scene s's LP at the M4 weight
  // w_r = p_s (`alpha_col_weights`) and broadcasts the same cut rows to
  // every scene, so the phase-0 LPs are proportional (probability ratio)
  // for any probabilities: compare the future-cost columns too.
  // `one_phi`: α_d stands for (p_d / p_s) α_s at unit cost 1 in every
  // scene, so its cost is not proportional and is not compared.
  check.compare_future_cost =
      m_options_.cut_sharing == CutSharingMode::multicut;
  check.progress_interval_s = 0.0;
  check.stop_requested = [this] { return setup_stop_requested(); };
  const auto result = SddpCutOracle::check_scene_exchangeability(
      planning_lp(), m_options_, check);
  if (result.stopped) {
    refuse("stop requested during the phase-0 check");
    return;
  }
  if (!result.exchangeable) {
    std::string details;
    for (const auto& line : result.differences) {
      details += "\n  " + line;
    }
    refuse(std::format("the phase-0 LPs of the scenes differ:{}", details));
    return;
  }
  if (!result.matrix_checked) {
    SPDLOG_WARN(
        "SDDP: shared_root_phase = auto: the phase-0 LPs are too large to "
        "compare their coefficients entry by entry: bounds, right-hand "
        "sides and costs agree, scenario-dependent coefficients would not "
        "be seen");
  }

  m_shared_root_ratio_.resize(num_scenes, 1.0);
  for (std::size_t s = 0; s < num_scenes && s < masses.size(); ++s) {
    m_shared_root_ratio_[s] = masses[s] / masses.front();
  }
  m_shared_root_lb_.assign(num_scenes, std::nullopt);
  m_shared_root_enabled_ = true;
  SPDLOG_INFO(
      "SDDP: shared_root_phase = auto: phase 0 is the same LP in all {} "
      "scenes ({:.2f} s check): training forward passes solve it once (scene "
      "{}) and the other scenes adopt its solution",
      num_scenes,
      result.seconds,
      uid_of(SceneIndex {0}));
}

bool SDDPMethod::shared_root_still_valid()
{
  if (!m_shared_root_enabled_) {
    return false;
  }
  const auto& sim = planning_lp().simulation();
  const auto p0 = PhaseIndex {0};
  const auto p0_uid = uid_of(p0);
  const auto disable = [this](const std::string& why)
  {
    m_shared_root_enabled_ = false;
    SPDLOG_WARN(
        "SDDP: shared_root_phase switched off for the rest of the solve: {}",
        why);
    return false;
  };
  const auto rows0 =
      planning_lp().system(SceneIndex {0}, p0).linear_interface().get_numrows();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto& sc : m_cut_store_.at(si)) {
      if (sc.type == CutType::Feasibility && sc.phase_uid == p0_uid) {
        return disable(std::format(
            "a feasibility cut was installed on phase 0 of scene {}, the "
            "phase-0 LPs may differ",
            uid_of(si)));
      }
    }
    const auto rows =
        planning_lp().system(si, p0).linear_interface().get_numrows();
    if (rows != rows0) {
      return disable(
          std::format("phase 0 of scene {} has {} rows against {} in scene {}",
                      uid_of(si),
                      rows,
                      rows0,
                      uid_of(SceneIndex {0})));
    }
  }
  return true;
}

bool SDDPMethod::adopt_shared_root_phase(SceneIndex leader,
                                         SceneIndex follower,
                                         IterationIndex iteration_index)
{
  const auto& sim = planning_lp().simulation();
  const auto p0 = PhaseIndex {0};
  const auto fi = static_cast<std::size_t>(follower);
  if (fi >= m_shared_root_ratio_.size() || fi >= m_shared_root_lb_.size()) {
    return false;
  }
  const double ratio = m_shared_root_ratio_[fi]
      / m_shared_root_ratio_[static_cast<std::size_t>(leader)];
  const auto& lead_vars = sim.state_variables(leader, p0);
  const auto& fol_vars = sim.state_variables(follower, p0);
  if (lead_vars.size() != fol_vars.size()) {
    return false;
  }
  const auto& lead_li = planning_lp().system(leader, p0).linear_interface();
  const auto& fol_li = planning_lp().system(follower, p0).linear_interface();
  const double so_ratio = lead_li.scale_objective() != 0.0
      ? fol_li.scale_objective() / lead_li.scale_objective()
      : 1.0;

  // State values (physical, re-expressed in the follower's column scale)
  // and the source reduced costs (raw: x col_scale ratio / scale_objective
  // ratio, x probability ratio).  The future-cost column of `one_phi`
  // scales with the probability ratio (α_d = (p_d / p_s) α_s, its cuts
  // are rescaled by p_d / p_s); the `multicut` varphi_r carry the same
  // cut rows in every scene and only their price follows p_s, so their
  // values are the leader's unscaled.
  const double alpha_ratio =
      m_options_.cut_sharing == CutSharingMode::one_phi ? ratio : 1.0;
  for (const auto& [lead, fol] : std::views::zip(lead_vars, fol_vars)) {
    const auto& lsv = lead.second;
    const auto& fsv = fol.second;
    if (lead.first.uid != fol.first.uid
        || lead.first.col_name != fol.first.col_name)
    {
      return false;
    }
    const auto fcol = fsv.col();
    if (fcol < fol_li.numcols_as_index()) {
      fsv.set_var_scale(fol_li.get_col_scale(fcol));
    }
    const bool is_alpha = lead.first.class_name == sddp_alpha_lp_class;
    const double phys = lsv.col_sol_physical() * (is_alpha ? alpha_ratio : 1.0);
    const double fvs = fsv.var_scale();
    fsv.set_col_sol(fvs != 0.0 ? phys / fvs : phys);
    const auto lcol = lsv.col();
    const double lcs =
        lcol < lead_li.numcols_as_index() ? lead_li.get_col_scale(lcol) : 1.0;
    const double fcs =
        fcol < fol_li.numcols_as_index() ? fol_li.get_col_scale(fcol) : 1.0;
    const double col_ratio = lcs != 0.0 ? fcs / lcs : 1.0;
    fsv.set_source_reduced_cost(lsv.source_reduced_cost() * ratio * col_ratio
                                / so_ratio);
  }

  // Per-phase results: objective terms scale with the probability ratio;
  // the objective constant is each scene's own (boundary-cut restitution).
  const auto& lst = m_scene_phase_states_[leader][p0];
  auto& fst = m_scene_phase_states_[follower][p0];
  const double c_lead = lead_li.get_obj_constant();
  const double c_fol = fol_li.get_obj_constant();
  const auto scale_obj = [&](double v)
  { return (ratio * (v - c_lead)) + c_fol; };
  fst.forward_full_obj_physical = scale_obj(lst.forward_full_obj_physical);
  fst.forward_objective = scale_obj(lst.forward_objective);
  fst.forward_future_cost = ratio * lst.forward_future_cost;
  fst.forward_accept_penalty = 0.0;
  fst.forward_agreement_rewards = ratio * lst.forward_agreement_rewards;
  fst.forward_interior = lst.forward_interior;
  fst.training_state_values = lst.training_state_values;
  fst.training_state_iteration = iteration_index;
  m_shared_root_lb_[fi] = fst.forward_full_obj_physical;

  m_phase_grid_.record(gtopt::uid_of(iteration_index),
                       uid_of(follower),
                       uid_of(p0),
                       GridCell::Forward);
  m_shared_root_adoptions_.fetch_add(1, std::memory_order_relaxed);
  SPDLOG_DEBUG("{}: phase 0 adopted from scene {} (ratio {:.6g}, opex={})",
               sddp_log("Forward",
                        gtopt::uid_of(iteration_index),
                        uid_of(follower),
                        uid_of(p0)),
               uid_of(leader),
               ratio,
               format_si(fst.forward_objective));
  return true;
}

}  // namespace gtopt
