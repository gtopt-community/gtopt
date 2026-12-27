/**
 * @file      sddp_method_alpha.cpp
 * @brief     SDDPMethod alpha-variable & state-variable lifecycle
 * @date      2026-04-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Sibling translation unit of ``sddp_method.cpp``; carries a
 * focused subset of ``SDDPMethod``'s member functions to keep
 * each TU under ~700 LoC.  Split landed in commit referenced by
 * Phase B of the gtopt-hygiene refactor.  See
 * ``include/gtopt/sddp_method.hpp`` for the class declaration
 * and ``source/sddp_method.cpp`` for the constructor / solver
 * lifecycle helpers.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/decision_variable_lp.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

void SDDPMethod::initialize_alpha_variables(SceneIndex scene_index)
{
  auto& phase_states = m_scene_phase_states_[scene_index];
  phase_states.resize(planning_lp().simulation().phases().size());

  // User-overridable FCF (piece 5 step 2a): when an active FutureCost element
  // carries `use_user_alpha`, the built-in α is registered INERT (cost 0, not a
  // state variable) so the user-authored α + cuts replace it.  The legacy
  // boundary-cut path leaves `suppress = false` → byte-for-byte unchanged.
  const bool suppress = gtopt::has_active_use_user_alpha(planning_lp());

  gtopt::register_alpha_variables(
      planning_lp(),
      scene_index,
      m_options_.scale_alpha,
      m_options_.cut_sharing,
      m_options_.boundary_cut_sharing,
      /*register_as_state_variable=*/!suppress,
      &m_options_.markov,
      /*terminal_phi_count=*/
      m_boundary_phi_count_,
      m_options_.release_after_alpha,
      [this] { return setup_stop_requested(); },
      m_options_.dependent_hydrology_mode == DependentHydrologyMode::persistent,
      /*terminal_alpha_per_scenario=*/!suppress
          && !m_options_.boundary_cuts_file.empty()
          && m_options_.boundary_cuts_mode != BoundaryCutsMode::noload);

  // Bootstrap pin for the USER α (dynamic AmplFutureCost, piece 5 step 2c).
  // The built-in α is pinned `lowb = uppb = 0` until a cut frees it (see
  // `register_alpha_on`); the user α — built by `DecisionVariableLP` with its
  // authored bounds (e.g. `[-1e9, +∞]`) — has no such pin, so the iter-0 LP
  // (no cuts yet) would let the priced (`cost > 0`) free-below α drive the
  // master unbounded below in the future-cost dimension.  Mirror the built-in
  // bootstrap: pin the user α to `[0, 0]` on every NON-terminal phase here,
  // then `bound_user_alpha` releases each when the first backward cut
  // referencing it is installed.  Gated on `suppress` (== use_user_alpha), so
  // the default path is byte-for-byte unchanged.  The pin is recorded into the
  // compress-replay channel via `record_col_bounds_dynamic` so a
  // `release_backend` + `ensure_backend` cycle preserves it.
  //
  // The TERMINAL phase is the exception: its user α is bounded from below by
  // the modeller's terminal `UserConstraint` (a STRUCTURAL row present from
  // LP-build time, e.g. `user_alpha + Σ wv·efin ≥ R`), plus the reservoirs'
  // physical `emax` bounds — exactly the analogue of how `load_boundary_cuts`
  // releases the terminal built-in α at load time (the cut, not the pin, bounds
  // α_T).  So release the terminal user α here unconditionally — leaving it
  // pinned would freeze `user_α_T = 0`, force the post-horizon value onto
  // dispatch/efin instead, and inflate the realised opex in the forward UB
  // estimator (it would strip 0 instead of the true negative cost-to-go).
  if (suppress) {
    if (const auto ua_uid = gtopt::active_user_alpha_uid(planning_lp())) {
      const auto& sim = planning_lp().simulation();
      const auto last_pi = sim.last_phase_index();
      for (const auto phase_index :
           iota_range<PhaseIndex>(0, sim.phase_count()))
      {
        const auto* ua_svar =
            find_user_alpha_state_var(sim, scene_index, phase_index, *ua_uid);
        if (ua_svar == nullptr) {
          continue;  // user α not registered on this cell (e.g. inactive stage)
        }
        if (phase_index == last_pi) {
          // Terminal phase: free the user α so the terminal UserConstraint —
          // not the bootstrap pin — bounds α_T (it may go negative, capturing
          // the post-horizon surplus value).  Symmetric with the boundary-cut
          // path (`bound_alpha` after load) so the realised UB matches.
          gtopt::bound_user_alpha(
              planning_lp(), scene_index, phase_index, *ua_uid);
        } else {
          gtopt::record_col_bounds_dynamic(planning_lp(),
                                           scene_index,
                                           phase_index,
                                           ua_svar->col(),
                                           0.0,
                                           0.0);
        }
      }
    }
  }
}

namespace
{
// Uniform M4 weight for every α column on a non-Markov layout —
// implementation detail of `alpha_col_weights` (THE public accessor);
// internal linkage keeps it that way.  Kept as ONE small function so
// the column pricing (`register_alpha_variables`) and the forward-pass
// UB strip read the identical weight.
//
// Pricing rule (Prop. M4, docs/formulation/sddp-cut-validity.md §8;
// ledger §1.2): w_r = p_s for every varphi_r — the normalized
// probability of the scene OWNING the LP, uniform across the N
// columns.  Collapses to 1/N under uniform probabilities.  Masses
// come from `scene_probability_masses` (single shared derivation).
//
// A zero-mass OWNING scene prices its columns 0, like the MK1 weight
// `p_s·P/pi` does: its dispatch is folded by p_s = 0, but the varphi_r
// columns of its LP still receive the other scenes' cuts (multicut routes
// scene r's cut onto varphi_r in EVERY scene-LP).  Priced 1/n_alpha they
// put `(1/N)·Σ_r varphi_r > 0` into the LP of a scene that has no
// probability, and the LB `Σ_s obj_s` then counts the future of the
// other scenes twice (p = (0, 1), terminal cost 100: LB 150).  The
// uniform 1/n_alpha fallback stays for the degenerate total ≤ 0 only
// (`scene_probability_masses` then makes every mass 1, so it never fires
// there either).
[[nodiscard]] double alpha_unit_cost(const SimulationLP& sim,
                                     SceneIndex scene_index,
                                     std::size_t n_alpha)
{
  if (n_alpha <= 1) {
    return 1.0;  // single-α layout: α carries the full cost-to-go.
  }
  const auto masses = scene_probability_masses(sim);
  double total = 0.0;
  for (const double p : masses) {
    total += p;
  }
  if (!(total > 0.0)) {
    return 1.0 / static_cast<double>(n_alpha);
  }
  const double own = masses[to_size(scene_index)];
  return own > 0.0 ? own / total : 0.0;
}

/// Weights of one α set outside the Markov / own-only rules: the
/// φ-expectation price on the terminal phase (@p terminal_phi_count > 0),
/// else the uniform M4 weight.
[[nodiscard]] std::vector<double> terminal_set_weights(
    const SimulationLP& sim,
    SceneIndex scene_index,
    std::size_t n_alpha,
    std::size_t terminal_phi_count)
{
  // Terminal φ-expectation layout (`BoundaryCutsMode::phi_expectation`):
  // the NVarPhi φ_j columns carry RAW (unfolded) per-hydrology boundary
  // cuts, so the whole probability composition rides on the column
  // price: `w_j = p_s / NVarPhi`, making the folded future term
  // `p_s · (1/NVarPhi) Σ_j Φ_j = p_s · E_j[Φ_j]` — the scene's
  // probability weighting composes exactly once (PLP prices each φ_j at
  // `1/NVarPhi` in its unfolded per-sim LP, `PlaCFFO = 1/NVarPhi` in
  // `defprbpd.f`; gtopt's per-scene LP is p_s-folded, hence the extra
  // p_s).  Same mass derivation as the M4 weight (`alpha_unit_cost`):
  // a zero-mass scene prices its φ_j columns 0 (its LP carries no
  // probability, so no terminal future either); only a degenerate
  // total ≤ 0 falls back to the uniform 1/scene_count (over SCENES, not
  // over the φ columns).
  if (terminal_phi_count > 0) {
    // The φ-expectation pricing requires the registered terminal layout
    // (`n_alpha`) to match the boundary CSV's NVarPhi (`terminal_phi_count`)
    // exactly — `register_alpha_variables` lays down `terminal_phi_count`
    // columns and the loader's `plane_rank` map keys cuts by rank in the same
    // sorted distinct-scene set (`boundary_cut_scene_count` pre-scan).  A
    // mismatch means the pre-scan and registration diverged — WARN rather than
    // silently fall through to the M4 pricing (which would misprice every
    // terminal φ_j at `p_s` instead of `p_s/NVarPhi`, inflating the terminal
    // FCF by NVarPhi and breaking the LB≤UB parity).
    if (terminal_phi_count != n_alpha) {
      SPDLOG_WARN(
          "phi_expectation terminal pricing: NVarPhi ({}) != registered α "
          "columns ({}) on scene {} — falling back to M4 pricing (terminal "
          "FCF will be mispriced; check the boundary_cut_scene_count pre-scan "
          "vs register_alpha_variables)",
          terminal_phi_count,
          n_alpha,
          to_size(scene_index));
    } else {
      const auto masses = scene_probability_masses(sim);
      double total = 0.0;
      for (const double p : masses) {
        total += p;
      }
      const double own = masses[to_size(scene_index)];
      double p_s = 0.0;
      if (!(total > 0.0)) {
        p_s =
            1.0 / static_cast<double>(std::max<std::size_t>(masses.size(), 1));
      } else if (own > 0.0) {
        p_s = own / total;
      }
      return std::vector<double>(n_alpha,
                                 p_s / static_cast<double>(terminal_phi_count));
    }
  }
  return std::vector<double>(n_alpha,
                             alpha_unit_cost(sim, scene_index, n_alpha));
}
}  // namespace

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
double terminal_shift_weight(const SimulationLP& sim,
                             SceneIndex scene_index,
                             std::size_t n_source,
                             std::size_t n_shifted,
                             std::size_t terminal_phi_count)
{
  if (!terminal_alpha_priced_by_probability(n_source, terminal_phi_count)) {
    return 1.0;  // one cost-1 α (per scenario: the shares add up to 1)
  }
  if (terminal_phi_count == 0) {
    return alpha_unit_cost(sim, scene_index, n_source)
        * static_cast<double>(n_shifted);
  }
  const auto masses = scene_probability_masses(sim);
  double total = 0.0;
  for (const double p : masses) {
    total += p;
  }
  if (!(total > 0.0)) {
    return 0.0;  // no scene
  }
  return (masses[to_size(scene_index)] / total)
      * (static_cast<double>(n_shifted)
         / static_cast<double>(terminal_phi_count));
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
std::vector<double> scenario_shares(const SceneLP& scene)
{
  const auto n = scene.scenarios().size();
  if (n <= 1) {
    return {1.0};
  }
  std::vector<double> shares;
  shares.reserve(n);
  double total = 0.0;
  for (const auto& scenario : scene.scenarios()) {
    shares.push_back(std::max(scenario.probability_factor(), 0.0));
    total += shares.back();
  }
  for (auto& share : shares) {
    share = total > 0.0 ? share / total : 1.0 / static_cast<double>(n);
  }
  return shares;
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// THE single mode-aware accessor for the per-column α pricing vector —
// `register_alpha_variables` (column pricing) and the forward-pass UB
// strip both call it, so the priced objective term and the stripped
// future-cost term are structurally unable to diverge.
std::vector<double> alpha_col_weights(const SimulationLP& sim,
                                      CutSharingMode cut_sharing,
                                      const MarkovChainConfig* markov,
                                      SceneIndex scene_index,
                                      std::size_t n_alpha,
                                      bool terminal_phase,
                                      std::size_t terminal_phi_count,
                                      bool own_only)
{
  // One α set per scenario on the last phase (boundary cuts and K > 1
  // scenarios in the scene): weights of ONE set, repeated per scenario.
  // Where the weight carries the scene probability it is split between
  // the scenarios; with cost 1 the cuts carry the scenario probability.
  if (terminal_phase) {
    const auto n_sets = sim.terminal_alpha_scenarios(scene_index);
    if (n_sets > 1 && n_alpha >= n_sets && n_alpha % n_sets == 0) {
      const auto n_source = n_alpha / n_sets;
      const auto one_set =
          terminal_set_weights(sim, scene_index, n_source, terminal_phi_count);
      const bool split =
          terminal_alpha_priced_by_probability(n_source, terminal_phi_count);
      const auto shares = scenario_shares(sim.scenes()[scene_index]);
      std::vector<double> weights;
      weights.reserve(n_alpha);
      for (std::size_t k = 0; k < n_sets; ++k) {
        const double share = split && k < shares.size() ? shares[k] : 1.0;
        for (const double w : one_set) {
          weights.push_back(w * share);
        }
      }
      return weights;
    }
  }

  // `DependentHydrologyMode::persistent` on a dependent (non-terminal)
  // multicut phase: PLP prices only the simulation's own future-cost
  // column there (`FijaVar`, plp-fijasimu.f: `ScalePhi/ScaleObj` on
  // `varphi_ISimul`, 0 on the others — identity transition).  The cut of
  // scene s on `varphi_s` is p_s-folded (it is built from the p_s-folded
  // scene LP), so the folded future term `p_s·Q_s` is `varphi_s` itself:
  // weight 1 on the own column, 0 elsewhere.  The multicut layout has one
  // column per scene in scene order, so the own column is `scene_index`.
  // Any other layout (single α, markov, terminal) keeps its own rule.
  if (own_only && !terminal_phase && cut_sharing == CutSharingMode::multicut
      && n_alpha > 1 && std::cmp_equal(n_alpha, sim.scene_count())
      && std::cmp_less(to_size(scene_index), n_alpha))
  {
    std::vector<double> weights(n_alpha, 0.0);
    weights[to_size(scene_index)] = 1.0;
    return weights;
  }
  // Markov-chain SDDP prices only NON-terminal phases with the MK1
  // per-state weights `w_{s,m'} = p_s·P[m(s)][m']/pi_{m'}` — the
  // terminal phase follows `boundary_cut_sharing` (uniform M4 pricing),
  // exactly as under multicut.  The `num_states == n_alpha` guard
  // doubles as a layout-consistency check: a column layout that does
  // not match the Markov configuration falls back to the same uniform
  // M4 rule the pricing would have used for that layout.
  if (!terminal_phase && markov_active(cut_sharing, markov)
      && markov->num_states == n_alpha)
  {
    return markov_alpha_weights(sim, *markov, scene_index);
  }
  return terminal_set_weights(
      sim, scene_index, n_alpha, terminal_phase ? terminal_phi_count : 0);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
bool phase_has_dependent_hydrology(const PhaseLP& phase) noexcept
{
  const auto& stages = phase.stages();
  return !stages.empty() && stages.back().is_dependent_hydrology();
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
bool phase_keeps_scene_hydrology(const SimulationLP& sim,
                                 PhaseIndex phase_index,
                                 DependentHydrologyMode mode) noexcept
{
  if (mode == DependentHydrologyMode::off) {
    return false;
  }
  if (!phase_index) {
    return true;  // phase 0 is the scene's own data, never re-drawn
  }
  const auto& phases = sim.phases();
  if (std::cmp_greater_equal(to_size(phase_index), phases.size())) {
    return false;
  }
  const auto& stages = phases[phase_index].stages();
  if (std::ranges::any_of(stages,
                          [](const auto& stage)
                          { return stage.is_dependent_hydrology(); }))
  {
    return true;
  }
  return mode == DependentHydrologyMode::persistent
      && phase_has_dependent_hydrology(phases[previous(phase_index)]);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// Adds α (future-cost) to every phase — including the last — with
// bootstrap `lowb = uppb = 0`.  α is pinned at zero until a cut
// arrives: backward-pass cuts free it on non-last phases and
// boundary / named hot-start cut loaders free it on the last
// phase.  Keeps the iter-0 LP bounded without a positive lower
// bound and keeps the last phase symmetric with the others — the
// only difference is *when* α gets bounded.
void register_alpha_variables(PlanningLP& planning_lp,
                              SceneIndex scene_index,
                              double scale_alpha,
                              CutSharingMode cut_sharing,
                              BoundaryCutSharingMode boundary_cut_sharing,
                              bool register_as_state_variable,
                              const MarkovChainConfig* markov,
                              std::size_t terminal_phi_count,
                              bool release_after,
                              const std::function<bool()>& stop_requested,
                              bool persistent_dependent_phases,
                              bool terminal_alpha_per_scenario)
{
  auto& sim = planning_lp.simulation();
  const auto& phases = sim.phases();
  const auto num_scenes = static_cast<std::size_t>(sim.scene_count());
  const auto n_phases = phases.size();

  // Under `multicut`, each scene-LP carries N future-cost columns
  // (`varphi_0..N-1`, one per SOURCE scene), each priced at the M4 weight
  // `w_r = p_s` — the normalized probability of the scene OWNING the LP,
  // uniform across the N columns (`alpha_unit_cost`; Prop. M4 in
  // `docs/formulation/sddp-cut-validity.md` §8).  Under uniform scene
  // probabilities this reproduces PLP's 1/N pricing (`defprbpd.f:810`)
  // exactly.  A scenario-s backward cut is later routed onto `varphi_s`
  // (uid = sddp_alpha_uid + s) in EVERY destination scene-LP, never the
  // destination's own α.  The per-scenario routing plus the M4 pricing make
  // the recursion the Bellman recursion of the stagewise-RESAMPLED process
  // with measure q_r = p_r — a certified LB for that process for any
  // probability vector (theorems M1/M4; the pre-M4 1/N pricing was unsound
  // for non-uniform probabilities, theorem M3).  The intermediate phases
  // follow `cut_sharing`; the terminal phase follows `boundary_cut_sharing`
  // (its boundary cuts land on the terminal α(s)).  Under
  // `cut_sharing = none`, n_alpha == 1 → the legacy single-α layout (uid 0).
  const bool intermediate_multi = (cut_sharing == CutSharingMode::multicut);
  const bool terminal_multi =
      (boundary_cut_sharing == BoundaryCutSharingMode::multicut);

  // Markov-chain SDDP (additive branch — `docs/formulation/sddp-markov.md`):
  // non-terminal phases carry M = num_states columns `varphi_0..M-1`
  // (uid = sddp_alpha_uid + m, same uid-offset scheme as multicut), each
  // priced `w_{s,m'} = p_s·P[m(s)][m'] / pi_{m'}` (theorem MK1) instead of
  // the uniform 1/n_alpha.  The terminal phase is untouched (it follows
  // `boundary_cut_sharing`, exactly as under multicut).
  const bool intermediate_markov = markov_active(cut_sharing, markov);

  // Add `n_alpha` α columns to `li` and register each as a state variable in
  // the registry selected by `kind`.  Shared by the forward system and (when
  // present) the parallel aperture system so both LPs carry α + its cuts.
  // `col_weights` carries exactly `n_alpha` objective weights from the
  // shared `alpha_col_weights` accessor (M4 uniform or MK1 per-state).
  const auto register_alpha_on = [&](LinearInterface& li,
                                     PhaseIndex pi,
                                     PhaseUid phase_uid,
                                     SystemKind kind,
                                     std::size_t n_alpha,
                                     std::span<const double> col_weights)
  {
    for (std::size_t s = 0; s < n_alpha; ++s) {
      // When the built-in α is suppressed (user-overridable FCF), the column
      // is still added (so the LP column layout / aperture mirroring is
      // unchanged) but priced at 0 — it is inert (pinned `lowb = uppb = 0`,
      // never priced, never floored, never cut).  The user's α + cuts drive
      // the FCF instead.  Otherwise the weight is the shared mode-aware
      // pricing rule (`alpha_col_weights`): 1.0 for single-α, w_r = p_s for
      // multicut, w_{s,m'} for markov — see the accessor's doc.
      const double col_cost = register_as_state_variable ? col_weights[s] : 0.0;
      const auto alpha_uid = sddp_alpha_uid + static_cast<Uid>(s);
      // α bootstrap: bidirectional pin `lowb = uppb = 0` keeps α at 0 until an
      // installed cut triggers `bound_alpha` to compute a floor (see the long
      // rationale below the loop).  `variable_uid` avoids a `-` in the column
      // label that CoinLpIO would reject.
      const auto alpha_sparse = SparseCol {
          .lowb = 0.0,
          .uppb = 0.0,
          .cost = col_cost,  // physical cost: α is in $ — M4 weight
                             // w_r = p_s under multicut (= 1/N for uniform
                             // probabilities), w_{s,m'} under markov (both
                             // via `alpha_col_weights`); scaling handled by
                             // emit_col_to_backend
          .is_state = true,
          .pin_scale = true,  // exempt α from Ruiz equilibration so all
                              // scenes share the same scale — prevents
                              // cut coefficient divergence under compress
          .scale = scale_alpha,
          .class_name = sddp_alpha_class_name,
          .variable_name = sddp_alpha_col_name,
          .variable_uid = alpha_uid,
          .context =
              make_scene_phase_context(sim.uid_of(scene_index), phase_uid),
      };
      const auto alpha_col = li.add_col(alpha_sparse);
      // When the built-in α is suppressed (user-overridable FCF), do NOT
      // register it as a state variable: `find_alpha_state_var` then returns
      // null, so `alpha_cols_on_cell` / `bound_alpha` / the cut router never
      // touch this column.  It stays pinned at `lowb = uppb = 0` with cost 0 —
      // fully inert — and the user-authored α drives the FCF instead.
      if (register_as_state_variable) {
        std::ignore = sim.add_state_variable(
            StateVariable::Key {
                .uid = alpha_uid,
                .col_name = sddp_alpha_col_name,
                .class_name = sddp_alpha_lp_class,
                .lp_key =
                    {
                        .scene_index = scene_index,
                        .phase_index = pi,
                        .kind = kind,
                    },
            },
            alpha_col,
            scale_alpha,  // var_scale: same as SparseCol.scale
            alpha_sparse.context);
      }
    }
  };

  for (auto&& [pi, phase] : enumerate<PhaseIndex>(phases)) {
    // `setup_honours_stop`: a stop request cancels the setup — skip the
    // remaining cells instead of restoring each from its snapshot.
    if (stop_requested && stop_requested()) {
      return;
    }
    const bool is_last = (to_size(pi) + 1 == n_phases);
    const bool multi = is_last ? terminal_multi : intermediate_multi;
    std::size_t n_alpha = multi ? std::max<std::size_t>(num_scenes, 1) : 1;
    // Markov: non-terminal phases carry M state columns; the terminal
    // phase stays mode-independent (boundary_cut_sharing layout).
    if (!is_last && intermediate_markov) {
      n_alpha = markov->num_states;
    }
    // `BoundaryCutsMode::phi_expectation`: the TERMINAL phase carries
    // NVarPhi φ_j columns — one per plane hydrology in the boundary
    // CSV (uid = sddp_alpha_uid + plane rank; NVarPhi is independent
    // of the run's scene count and MAY exceed it).  Overrides the
    // `boundary_cut_sharing` terminal layout (`initialize_solver`
    // rejects the multicut+phi combination up front).  Pricing:
    // `w_j = p_s / NVarPhi` via the shared accessor below.
    if (is_last && terminal_phi_count > 0) {
      n_alpha = terminal_phi_count;
    }
    // Boundary cuts price the end state of ONE scenario: with K > 1
    // scenarios in the scene the last phase carries K α sets.  Set the
    // count before the weights below read it.
    if (is_last && terminal_alpha_per_scenario && register_as_state_variable) {
      const auto n_sets = std::max<std::size_t>(
          sim.scenes()[scene_index].scenarios().size(), 1);
      sim.set_terminal_alpha_scenarios(scene_index, n_sets);
      n_alpha *= n_sets;
    }
    // ONE accessor for the per-column objective weights — the same
    // `alpha_col_weights` the forward-pass UB strip reads, so pricing
    // and strip cannot diverge (M4 / MK1 / φ-expectation selection
    // lives inside it).
    const auto col_weights = alpha_col_weights(
        sim,
        cut_sharing,
        markov,
        scene_index,
        n_alpha,
        is_last,
        terminal_phi_count,
        persistent_dependent_phases && phase_has_dependent_hydrology(phase));

    // Mirror α onto the aperture system (if any) so the backward-pass
    // aperture clones carry α and the cuts installed on it.  Independent
    // idempotency check against the aperture registry.
    if (auto* ap_sys = planning_lp.aperture_system(scene_index, pi);
        ap_sys != nullptr
        && find_alpha_state_var(sim, scene_index, pi, SystemKind::aperture)
            == nullptr)
    {
      register_alpha_on(ap_sys->linear_interface(),
                        pi,
                        phase.uid(),
                        SystemKind::aperture,
                        n_alpha,
                        col_weights);
      // Low-memory: drop the backend this registration just loaded (the α
      // columns are recorded for replay).  No-op under `off`.
      if (release_after) {
        ap_sys->release_backend();
        // `share_cell_scales`: share this cell's scale vectors with its
        // sibling scenes now that it is released (no-op when off).
        ap_sys->linear_interface().park_released_cell();
      }
    }

    if (find_alpha_state_var(sim, scene_index, pi) != nullptr) {
      continue;  // forward α already registered — idempotent
    }
    // Forward α.  Bootstrap pin `lowb = uppb = 0` keeps α at 0 until an
    // installed cut triggers `bound_alpha` to compute a floor.  In iter-0
    // the forward LP has no cuts and α has cost `scale_alpha > 0`, so the
    // minimiser would drive α to its floor anyway — but without the pin the
    // Chinneck Phase-1 elastic filter (which zeros every objective
    // coefficient, α included) leaves α a free basic variable, contaminating
    // captured trial values and the bcut fallback's Z.  Phase 0's α is later
    // released by the backward pass's final `bound_alpha(scene, 0)` call.
    auto& fwd_sys = planning_lp.system(scene_index, pi);
    register_alpha_on(fwd_sys.linear_interface(),
                      pi,
                      phase.uid(),
                      SystemKind::forward,
                      n_alpha,
                      col_weights);
    // Low-memory: `add_col` reconstructed this cell's backend; release it
    // right away instead of keeping every cell of every scene live until
    // the post-initialisation release sweep.  The α columns are recorded
    // as dynamic columns and replayed on the next `ensure_backend`.  On
    // the CEN 2y case (936 cells) this removes a ~1.7 GiB init-time peak
    // under `compress`.  No-op under `off`.
    if (release_after) {
      fwd_sys.release_backend();
      // `share_cell_scales`: the reconstruct above gave this cell private
      // scale vectors; share them with its sibling scenes again right
      // away, so at most the cells in flight hold a private copy.  No-op
      // when off.
      fwd_sys.linear_interface().park_released_cell();
    }
  }
}

void SDDPMethod::bound_alpha(SceneIndex scene_index, PhaseIndex phase_index)
{
  gtopt::bound_alpha(planning_lp(), scene_index, phase_index);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// Provides the shared free-α primitive used by both `SDDPMethod`
// (backward / feasibility / aperture cut paths) and
// `load_boundary_cuts_csv` (last-phase boundary-cut install).
//
// ── Terminal α≥0 floor ────────────────────────────────────────────
// At the SDDP horizon's last phase, α represents the future cost
// beyond the planning horizon.  Under the gtopt convention every
// stage cost is non-negative (dispatch cost, demand-failure penalty,
// CAPEX annualisation, slack penalties), so the true value function
// is non-negative and α_T ≥ 0 is always a valid weak lower bound.
//
// Boundary cuts (`load_boundary_cuts_csv`) impose α + Σ coef·v ≥ rhs
// at the last phase to ENCODE the value-function support points from
// PLP's planos data, but the cuts only cover the trial-state regions
// they were generated at.  Aperture-perturbed trial states can land
// outside the cuts' polyhedral approximation, leaving α effectively
// unbounded below on those branches.  the plain-variant hydrothermal case
// iter-20 LB collapse (every aperture at p51 returning
// `CPX_STAT_UNBOUNDED`) is the visible symptom.
//
// Pinning α's column lower bound at `0` instead of `-∞` at the last
// phase gives an unconditional safety net.  When boundary cuts
// produce a tighter (positive) bound, they dominate via the cut row;
// when they don't, the column bound prevents the unbounded behaviour.
// Both paths are mathematically correct.
//
// Non-terminal phases keep the `-∞` release: cuts on α_t for
// intermediate phases accumulate during the SDDP backward sweep, and
// the bootstrap pin at iter-0 (`uppb = lowb = 0`) is preserved until
// the first cut row arrives.
void bound_alpha(PlanningLP& planning_lp,
                 SceneIndex scene_index,
                 PhaseIndex phase_index,
                 SystemKind kind)
{
  apply_alpha_floor(planning_lp, scene_index, phase_index, kind);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// Sets raw col bounds on the live backend AND records them into the
// compress-replay channel.  `set_col_low_raw` / `set_col_upp_raw` route through
// `set_col_bounds_raw`, which (when not mid-replay and not a throwaway clone)
// writes the pending-col-bounds map keyed by column index — that map is
// replayed by `apply_post_load_replay` after every `ensure_backend`, so the
// bounds survive a `LowMemoryMode::compress` release/reload cycle.  No-op when
// the cell's system is absent or `col` is out of range.
void record_col_bounds_dynamic(PlanningLP& planning_lp,
                               SceneIndex scene_index,
                               PhaseIndex phase_index,
                               ColIndex col,
                               double lowb,
                               double uppb,
                               SystemKind kind) noexcept
{
  SystemLP* sys_ptr = (kind == SystemKind::aperture)
      ? planning_lp.aperture_system(scene_index, phase_index)
      : &planning_lp.system(scene_index, phase_index);
  if (sys_ptr == nullptr || col == ColIndex {unknown_index}) {
    return;
  }
  auto& sys = *sys_ptr;
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();
  if (col >= li.numcols_as_index()) {
    return;
  }
  // `±DblMax` passes through `normalize_bound` to the solver's infinity; finite
  // values are written raw (the user α has `var_scale = 1`, so raw ==
  // physical).
  li.set_col_low_raw(col, lowb);
  li.set_col_upp_raw(col, uppb);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// Release the user α's bootstrap pin (piece 5 step 2c).  The user α is a single
// column (NOT N `varphi_s`) priced `cost > 0`; once its first user cut is
// installed, free it to `[-∞, +∞]` so the cut — not the bootstrap pin — bounds
// the cost-to-go.  The user's own `UserConstraint` cuts provide the floor, so
// (unlike the built-in `bound_alpha`) no cut-derived floor projection is
// needed.
void bound_user_alpha(PlanningLP& planning_lp,
                      SceneIndex scene_index,
                      PhaseIndex phase_index,
                      Uid user_alpha_uid,
                      SystemKind kind)
{
  const auto* ua_svar = find_user_alpha_state_var(
      planning_lp.simulation(), scene_index, phase_index, user_alpha_uid, kind);
  if (ua_svar == nullptr) {
    return;  // user α not registered on this cell — nothing to release.
  }
  record_col_bounds_dynamic(planning_lp,
                            scene_index,
                            phase_index,
                            ua_svar->col(),
                            -LinearProblem::DblMax,
                            LinearProblem::DblMax,
                            kind);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// Consolidates the "only release α for cuts that actually reference α"
// gate used by every optimality-cut install site.  Prevents an
// optimality cut whose α coefficient was filtered at save time (e.g.
// by `cut_coeff_eps`) or a pure state-coupling cut from releasing
// the bootstrap pin, which would let α drift negative under the
// bidirectional α bootstrap (observed on the large hydrothermal case as LB=0).
void bound_alpha_for_cut(PlanningLP& planning_lp,
                         SceneIndex scene_index,
                         PhaseIndex phase_index,
                         const SparseRow& cut,
                         SystemKind kind)
{
  const auto& sim = planning_lp.simulation();

  // User-overridable FCF (piece 5 step 2c): when the user α is active, the
  // cut's future-cost column is the USER α, not the (suppressed, inert)
  // built-in α. Release the user α's bootstrap pin iff this cut references it.
  // Compress-safe element read.  Default path (no FutureCost / use_user_alpha
  // unset) skips this block entirely → byte-for-byte unchanged.
  if (const auto ua_uid = gtopt::active_user_alpha_uid(planning_lp)) {
    const auto* ua_svar =
        find_user_alpha_state_var(sim, scene_index, phase_index, *ua_uid, kind);
    if (ua_svar != nullptr && cut.cmap.contains(ua_svar->col())) {
      bound_user_alpha(planning_lp, scene_index, phase_index, *ua_uid, kind);
    }
    // The built-in α is inert under use_user_alpha (never registered as a state
    // variable, pinned at 0); fall through is harmless (alpha_cols is empty),
    // but returning early keeps the intent explicit and avoids the no-op floor
    // scan.
    return;
  }

  // Fire iff the cut references ANY future-cost column on this cell.
  // Single-α modes register only `varphi_0`; under multicut a scenario-s
  // backward cut references its own `varphi_s`.  `bound_alpha` →
  // `apply_alpha_floor` then re-floors every `varphi` from its own cuts
  // (idempotent for the columns this cut doesn't touch).
  const auto alpha_cols =
      alpha_cols_on_cell(sim, scene_index, phase_index, kind);
  const bool references_alpha = std::ranges::any_of(
      alpha_cols, [&](const auto& cu) { return cut.cmap.contains(cu.first); });
  if (!references_alpha) {
    return;  // cut does not reference α — leave the bootstrap pin.
  }
  bound_alpha(planning_lp, scene_index, phase_index, kind);
}

namespace
{

/// Process-wide `AlphaFloorBatchMode`, seeded once from the environment.
[[nodiscard]] std::atomic<AlphaFloorBatchMode>& alpha_floor_batch_mode_ref()
{
  static std::atomic<AlphaFloorBatchMode> mode {
      [] -> AlphaFloorBatchMode
      {
        // NOLINTNEXTLINE(concurrency-mt-unsafe)
        const char* const env = std::getenv("GTOPT_ALPHA_FLOOR_PER_CUT");
        const bool per_cut = env != nullptr && env[0] != '\0' && env[0] != '0';
        return per_cut ? AlphaFloorBatchMode::per_cut
                       : AlphaFloorBatchMode::batched;
      }(),
  };
  return mode;
}

}  // namespace

AlphaFloorBatchMode alpha_floor_batch_mode() noexcept
{
  return alpha_floor_batch_mode_ref().load(std::memory_order_relaxed);
}

void set_alpha_floor_batch_mode(AlphaFloorBatchMode mode) noexcept
{
  alpha_floor_batch_mode_ref().store(mode, std::memory_order_relaxed);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// One α release / re-floor for a whole batch of already-recorded cuts.
// See the declaration for the equivalence argument with the per-cut loop.
void bound_alpha_for_cuts(PlanningLP& planning_lp,
                          SceneIndex scene_index,
                          PhaseIndex phase_index,
                          std::span<const SparseRow> cuts,
                          SystemKind kind)
{
  if (cuts.empty()) {
    return;
  }
  const auto per_cut = [&]
  {
    for (const auto& cut : cuts) {
      bound_alpha_for_cut(planning_lp, scene_index, phase_index, cut, kind);
    }
  };
  if (cuts.size() == 1
      || alpha_floor_batch_mode() == AlphaFloorBatchMode::per_cut)
  {
    per_cut();
    return;
  }

  const auto& sim = planning_lp.simulation();

  // User-authored α: the release is a constant `[-inf, +inf]` write, so
  // once is the same as once per referencing cut.
  if (const auto ua_uid = gtopt::active_user_alpha_uid(planning_lp)) {
    const auto* ua_svar =
        find_user_alpha_state_var(sim, scene_index, phase_index, *ua_uid, kind);
    if (ua_svar != nullptr
        && std::ranges::any_of(cuts,
                               [&](const SparseRow& cut)
                               { return cut.cmap.contains(ua_svar->col()); }))
    {
      bound_user_alpha(planning_lp, scene_index, phase_index, *ua_uid, kind);
    }
    return;
  }

  const auto alpha_cols =
      alpha_cols_on_cell(sim, scene_index, phase_index, kind);
  const auto alpha_refs = [&](const SparseRow& cut)
  {
    return std::ranges::count_if(alpha_cols,
                                 [&](const auto& cu)
                                 { return cut.cmap.contains(cu.first); });
  };
  if (std::ranges::none_of(
          cuts, [&](const SparseRow& cut) { return alpha_refs(cut) > 0; }))
  {
    return;  // no cut of the batch references α — leave the bootstrap pin.
  }

  // `apply_alpha_floor` reads the bounds of every non-α column of a cut;
  // the only bounds it WRITES are the α columns'.  A second application
  // can therefore differ from the first only when one cut row carries two
  // α columns (one α's floor then reads the other's freshly written
  // bounds).  Keep the per-cut sequence for that layout.
  if (alpha_cols.size() > 1) {
    const SystemLP* const sys = (kind == SystemKind::aperture)
        ? planning_lp.aperture_system(scene_index, phase_index)
        : &planning_lp.system(scene_index, phase_index);
    if (sys != nullptr
        && std::ranges::any_of(sys->linear_interface().active_cuts(),
                               [&](const SparseRow& cut)
                               { return alpha_refs(cut) > 1; }))
    {
      per_cut();
      return;
    }
  }

  bound_alpha(planning_lp, scene_index, phase_index, kind);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// Derives a universal lower-bound floor on α at a given (scene, phase)
// from the cuts already installed there and pins α's column lower
// bound at it.  Closes the "aperture clone returns CPX_STAT_UNBOUNDED"
// hole observed on the plain-variant hydrothermal case at iter 20+: boundary
// cuts cover only the trial-state regions they were generated at, and
// aperture-perturbed states can fall outside that polyhedral
// approximation.  The cut-derived floor is mathematically tighter
// than a flat ``α ≥ seed`` because it folds in the per-cut RHS and
// coefficients; it is also strictly above ``−∞`` whenever at least
// one cut is installed, so the column is never left unbounded below.
//
// ── State-variable formulation ──────────────────────────────────────
// A cut couples α to a set S of STATE VARIABLES `s` — NOT only reservoir
// `efin`: any registered state column (battery energy, etc.) can appear,
// each with a SIGNED subgradient `g_s` and a SIGNED feasible value range
// `x_s ∈ [x_s_min, x_s_max]` (x_s_min may be < 0).  The cut is
//
//     α + Σ_{s∈S} g_s · x_s ≥ rhs        ⇒   α ≥ rhs − Σ_s g_s · x_s.
//
// Taking the extremes of `g_s · x_s` over the state box gives a CONSTANT
// (state-independent) signed box on the α column:
//
//     floor_cut = rhs − Σ_s max(g_s·x_s_min, g_s·x_s_max)
//     ceil_cut  = rhs − Σ_s min(g_s·x_s_min, g_s·x_s_max)     [bound_above]
//
// Per state variable, by the SIGN of `g_s` (correct for any sign of x_s):
//   g_s > 0 →  max = g_s·x_s_max,  min = g_s·x_s_min
//   g_s < 0 →  max = g_s·x_s_min,  min = g_s·x_s_max
// `max(...)` (the largest subtrahend) makes the floor weakest/safest;
// `min(...)` (smallest subtrahend) makes the ceiling loosest.  Across
// multiple cuts: floor = min_k floor_cut (rows enforce the tight max),
// ceil = max_k ceil_cut.  α is SIGNED — floor may be < 0, ceil > 0; the
// seed-0 floor is only a fallback when no cut references α.
//
// ── Unit conventions ────────────────────────────────────────────────
// All arithmetic runs in physical-space units.  ``active_cuts()``
// returns rows BEFORE ``compose_physical``.  Column bounds are read
// via ``get_col_low()`` / ``get_col_upp()``.  The floor is written via
// ``set_col_low(α, floor_phys)`` (divides by ``scale_alpha``).
//
// ── Infinity propagation ────────────────────────────────────────────
// If the bound that achieves the worst-case subtrahend is unbounded,
// the cut contributes no useful floor — skip it.  Unboundedness is
// tested against raw LP bounds via ``li.is_pos_inf()`` /
// ``li.is_neg_inf()`` to avoid unit mismatches on columns with
// ``col_scale ≠ 1``.
void apply_alpha_floor(PlanningLP& planning_lp,
                       SceneIndex scene_index,
                       PhaseIndex phase_index,
                       SystemKind kind,
                       bool bound_above)
{
  const auto& sim = planning_lp.simulation();

  // Select the forward or aperture system for this cell.  When the aperture
  // system is requested but absent, there is nothing to floor.
  SystemLP* sys_ptr = (kind == SystemKind::aperture)
      ? planning_lp.aperture_system(scene_index, phase_index)
      : &planning_lp.system(scene_index, phase_index);
  if (sys_ptr == nullptr) {
    return;
  }

  // Enumerate every α (future-cost) column on this cell.  Each `varphi_s` is
  // floored INDEPENDENTLY from the cuts that reference it, so a scenario-s cut
  // never floors scenario-d's future-cost column (the cross-scene routing in
  // `share_cuts_for_phase` keeps each scenario's cuts pinned to its own
  // `varphi_s`).  The uid-keyed `update_dynamic_col_bounds` overload below
  // mirrors each release into the correct replay entry — the name-only overload
  // would always match `varphi_0`.
  const auto alpha_cols =
      alpha_cols_on_cell(sim, scene_index, phase_index, kind);
  if (alpha_cols.empty()) {
    return;
  }

  auto& sys = *sys_ptr;
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();

  // Columns of this cell pinned by an INCOMING state link (the dependent
  // columns of the previous phase's state variables).  Their LP bounds are
  // the forward trial value, not the variable's box.  A hydro cut never
  // references them (it is written on `efin`, the dependent is `sini`),
  // but an implicit cross-phase state such as a `global` DecisionVariable
  // uses ONE column per phase as both the dependent of phase p−1 and the
  // source of phase p+1, so its cuts do.  Flooring α from the trial
  // value would freeze the cut's value at that point as α's lower bound
  // for every later trial (LB above the optimum), so such a column is
  // treated as unbounded and the cut contributes no floor.  The aperture
  // LP is a clone of the forward one, so the column indices coincide.
  std::vector<ColIndex> pinned_cols;
  if (phase_index > PhaseIndex {0}) {
    for (const auto& svar :
         sim.state_variables(scene_index, previous(phase_index))
             | std::views::values)
    {
      for (const auto& dep : svar.dependent_variables()) {
        if (dep.phase_index() == phase_index
            && dep.scene_index() == scene_index)
        {
          pinned_cols.push_back(dep.col());
        }
      }
    }
  }

  for (const auto& [alpha_col, alpha_uid] : alpha_cols) {
    // Re-read the bounds on every α column: the set_col_upp/low calls at
    // the end of this body invalidate the LpCache, and the *_raw spans
    // point into it (heap-use-after-free under multicut, found by TSan).
    // PHYSICAL bounds for coef_phys · v_phys multiplication.
    const auto col_low_phys = li.get_col_low();
    const auto col_upp_phys = li.get_col_upp();
    // RAW bounds for unboundedness check (same units as li.infinity()).
    const auto col_low_raw = li.get_col_low_raw();
    const auto col_upp_raw = li.get_col_upp_raw();

    // One cut's α floor / ceil contribution from the OTHER columns'
    // physical bounds (α itself is the column being bounded, so it is
    // skipped).  Returns {floor, ceil}; each is nullopt when that side is
    // unbounded (a free column makes the corresponding bound non-binding).
    // ``ceil`` is computed only when ``bound_above``.  Extracted from the
    // per-(alpha, cut) loop below so the floor/ceil accumulation reads as
    // a min/max over a named per-cut quantity.
    const auto cut_alpha_bound = [&](const SparseRow& cut, ColIndex skip_col)
        -> std::pair<std::optional<double>, std::optional<double>>
    {
      double sup_sum_phys = 0.0;  // Σ max(coef·v) → floor = rhs − sup_sum
      double inf_sum_phys = 0.0;  // Σ min(coef·v) → ceil  = rhs − inf_sum
      bool sup_unbounded = false;
      bool inf_unbounded = false;
      for (const auto& [col, coef_phys] : cut.cmap) {
        if (col == skip_col || coef_phys == 0.0) {
          continue;
        }
        if (std::ranges::contains(pinned_cols, col)) {
          sup_unbounded = true;
          inf_unbounded = true;
          continue;
        }
        const double v_min_phys = col_low_phys[col];
        const double v_max_phys = col_upp_phys[col];
        const auto c = static_cast<size_t>(col);
        if (coef_phys > 0.0) {
          // max(coef·v) = coef·v_max ; min(coef·v) = coef·v_min
          if (li.is_pos_inf(col_upp_raw[c])) {
            sup_unbounded = true;
          } else {
            sup_sum_phys += coef_phys * v_max_phys;
          }
          if (li.is_neg_inf(col_low_raw[c])) {
            inf_unbounded = true;
          } else {
            inf_sum_phys += coef_phys * v_min_phys;
          }
        } else {
          // max(coef·v) = coef·v_min ; min(coef·v) = coef·v_max
          if (li.is_neg_inf(col_low_raw[c])) {
            sup_unbounded = true;
          } else {
            sup_sum_phys += coef_phys * v_min_phys;
          }
          if (li.is_pos_inf(col_upp_raw[c])) {
            inf_unbounded = true;
          } else {
            inf_sum_phys += coef_phys * v_max_phys;
          }
        }
      }
      std::optional<double> floor;
      std::optional<double> ceil;
      if (!sup_unbounded) {
        floor = cut.lowb - sup_sum_phys;
      }
      if (bound_above && !inf_unbounded) {
        ceil = cut.lowb - inf_sum_phys;
      }
      return {floor, ceil};
    };
    double tightest_floor_phys = 0.0;
    bool any_cut_floor = false;
    // Symmetric CEILING accumulator (only used when `bound_above`).  The
    // ceiling is the LOOSEST (largest) upper bound across cuts:
    //   ceil_cut = rhs − Σⱼ min(coefⱼ·vⱼ)   with min(coefⱼ·vⱼ) over [vⱼ_min,
    //   vⱼ_max] = coefⱼ·vⱼ_min for coefⱼ>0, coefⱼ·vⱼ_max for coefⱼ<0.
    // At the optimum α equals the highest binding cut floor, which never
    // exceeds that cut's own ceiling — so α ≤ max_k ceil_k is valid and
    // does not cut the optimum.  Taking the MAX across cuts keeps it loose.
    double loosest_ceil_phys = 0.0;
    bool any_cut_ceil = false;
    std::size_t cuts_with_alpha = 0;
    for (const auto& cut : li.active_cuts()) {
      if (!cut.cmap.contains(alpha_col)) {
        continue;
      }
      ++cuts_with_alpha;

      const auto [cut_floor_phys, cut_ceil_phys] =
          cut_alpha_bound(cut, alpha_col);
      if (cut_floor_phys) {
        tightest_floor_phys = any_cut_floor
            ? std::min(tightest_floor_phys, *cut_floor_phys)
            : *cut_floor_phys;
        any_cut_floor = true;
      }
      // ``cut_ceil_phys`` is populated only when ``bound_above`` (the
      // lambda guards on it), so no extra check is needed here.
      if (cut_ceil_phys) {
        loosest_ceil_phys = any_cut_ceil
            ? std::max(loosest_ceil_phys, *cut_ceil_phys)
            : *cut_ceil_phys;
        any_cut_ceil = true;
      }
    }

    // Upper bound: default +∞ (lift from the bootstrap pin's 0 so cuts can
    // be satisfied — and so future SDDP cuts can push α up).  When
    // `bound_above` is requested AND at least one cut produced a bounded
    // ceiling, clamp α from above to the loosest cut-derived ceiling,
    // turning α into a finite box `[floor, ceil]` (the GPU-clean form, no
    // free column).  `set_col_upp` divides by α's col_scale (= scale_alpha)
    // just like `set_col_low`, and `ceil` is in the rebased-physical frame
    // (`cut.lowb` already carries the mean-shift offset `c`).
    const double upper_phys = (bound_above && any_cut_ceil)
        ? loosest_ceil_phys
        : LinearProblem::DblMax;
    if (li.is_pos_inf(upper_phys) || li.is_neg_inf(upper_phys)) {
      li.set_col_upp_raw(alpha_col, upper_phys);
    } else {
      li.set_col_upp(alpha_col, upper_phys);
    }
    // `alpha_floor_mode = auto` (#947): when the cost-to-go after this
    // phase is provably >= 0 (build-time objective scan,
    // `SDDPMethod::prove_future_cost_nonnegative`), α >= 0 is valid, and
    // `max(0, box min)` removes the linear-extrapolation hole of a steep
    // early cut (α floored at −705 M USD per scene on CEN cases).  Only
    // with the proof: never clamp to 0 otherwise (negative-cost units,
    // terminal FCF, user α).  `box_min` keeps the box minimum.
    if (planning_lp.options().sddp_alpha_floor_mode()
            == AlphaFloorMode::auto_nonneg
        && planning_lp.future_cost_nonnegative(phase_index))
    {
      tightest_floor_phys = std::max(tightest_floor_phys, 0.0);
    } else if (cuts_with_alpha > 0 && !any_cut_floor) {
      // Every cut has a state without a bound on its worst side (a ledger
      // without `emax`): the box gives NO floor.  Keeping the initial 0
      // would clamp a negative cost-to-go to 0 and lose it (Laja / Maule
      // agreements: irrigation revenues of 2 G USD vanished, LB above UB).
      // The cuts themselves bound alpha.
      tightest_floor_phys = -LinearProblem::DblMax;
    }
    // Optional user floor (`sddp_options.alpha_min`): the cost-to-go of
    // a non-negative-cost model is ≥ 0, so `max(cut floor, alpha_min)`
    // stays valid while removing the linear-extrapolation hole.
    if (const auto alpha_min = planning_lp.options().sddp_alpha_min()) {
      tightest_floor_phys = std::max(tightest_floor_phys, *alpha_min);
    }
    // Use the raw setter for ±∞ sentinel floor values to avoid
    // set_col_low's internal division by col_scale on sentinels.
    if (li.is_pos_inf(tightest_floor_phys)
        || li.is_neg_inf(tightest_floor_phys))
    {
      li.set_col_low_raw(alpha_col, tightest_floor_phys);
    } else {
      li.set_col_low(alpha_col, tightest_floor_phys);
    }
    // uid-keyed update so the correct `varphi_s` replay entry is mirrored
    // under multicut (all N share class/variable name, differ only by uid).
    std::ignore = sys.update_dynamic_col_bounds(sddp_alpha_class_name,
                                                sddp_alpha_col_name,
                                                alpha_uid,
                                                tightest_floor_phys,
                                                upper_phys);

    SPDLOG_DEBUG("SDDP: α floor at (s{} p{} uid{}) → {:.6e} from {} cut(s)",
                 sim.uid_of(scene_index),
                 sim.uid_of(phase_index),
                 alpha_uid,
                 tightest_floor_phys,
                 cuts_with_alpha);
  }
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
bool future_cost_columns_pinned(
    std::span<const double> col_low,
    std::span<const double> col_upp,
    std::span<const double> obj,
    std::span<const std::pair<ColIndex, Uid>> alpha_cols) noexcept
{
  const auto n = std::min({col_low.size(), col_upp.size(), obj.size()});
  return std::ranges::any_of(
      alpha_cols,
      [&](const std::pair<ColIndex, Uid>& entry)
      {
        const auto j = static_cast<std::size_t>(entry.first);
        return j < n && obj[j] != 0.0 && col_low[j] == 0.0 && col_upp[j] == 0.0;
      });
}

bool SDDPMethod::target_future_cost_pinned(SceneIndex scene_index,
                                           PhaseIndex phase_index,
                                           SystemLP& sys,
                                           SystemKind kind)
{
  const auto& sim = planning_lp().simulation();
  if (phase_index == sim.last_phase_index()
      || planning_lp().future_cost_nonnegative(phase_index))
  {
    return false;
  }
  const auto cols = alpha_cols_on_cell(sim, scene_index, phase_index, kind);
  if (cols.empty()) {
    return false;
  }
  sys.ensure_lp_built();
  const auto& li = sys.linear_interface();
  return future_cost_columns_pinned(
      li.get_col_low_raw(), li.get_col_upp_raw(), li.get_obj_coeff(), cols);
}

void SDDPMethod::note_pinned_alpha_cut_skip(IterationIndex iteration_index,
                                            SceneIndex scene_index,
                                            PhaseIndex phase_index)
{
  m_pinned_alpha_cuts_skipped_.fetch_add(1, std::memory_order_relaxed);
  SPDLOG_DEBUG(
      "{}: no optimality cut for p{}: the future cost of this phase is "
      "still pinned at 0 (no cut released it) and is not proven >= 0, so "
      "a cut built here could over-estimate it",
      sddp_log("Backward",
               gtopt::uid_of(iteration_index),
               uid_of(scene_index),
               uid_of(phase_index)),
      uid_of(previous(phase_index)));
}

ObjectiveBoxMinimum objective_box_minimum(std::span<const double> obj,
                                          std::span<const double> col_low,
                                          std::span<const double> col_upp,
                                          std::span<const ColIndex> skip_cols,
                                          double constant) noexcept
{
  ObjectiveBoxMinimum out {
      .value = constant,
      .magnitude = std::abs(constant),
  };
  const auto n = std::min({obj.size(), col_low.size(), col_upp.size()});
  for (std::size_t j = 0; j < n; ++j) {
    const double c = obj[j];
    if (c == 0.0) {
      continue;
    }
    const ColIndex col {static_cast<Index>(j)};
    if (std::ranges::contains(skip_cols, col)) {
      continue;
    }
    // min over [low, upp] of c·x: at low for c > 0, at upp for c < 0
    // (an infinite bound there gives −∞; NaN propagates).
    const double term = (c > 0.0) ? c * col_low[j] : c * col_upp[j];
    out.value += term;
    out.magnitude += std::abs(term);
    if (!out.most_negative || !(term >= out.most_negative_term)) {
      out.most_negative = col;
      out.most_negative_term = term;
    }
  }
  return out;
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
bool objective_terms_nonnegative(std::span<const double> obj,
                                 std::span<const double> col_low,
                                 std::span<const double> col_upp,
                                 std::span<const ColIndex> skip_cols,
                                 double constant) noexcept
{
  const auto m =
      objective_box_minimum(obj, col_low, col_upp, skip_cols, constant);
  // `>=` is false on NaN; the tolerance absorbs the cancellation of the
  // demand-failure constant against the served-load terms.
  return std::isfinite(m.value)
      && m.value >= -1e-9 * std::max(1.0, m.magnitude);
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// One-line wrapper around `apply_alpha_floor` that targets the last
// phase with the universal weak floor ``α_T ≥ 0`` (cost-to-go is
// non-negative under non-negative stage costs).
void apply_terminal_alpha_floor(PlanningLP& planning_lp, SceneIndex scene_index)
{
  apply_alpha_floor(
      planning_lp, scene_index, planning_lp.simulation().last_phase_index());
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// One unified cut-install entry point: releases α iff optimality +
// cut references α, then adds the row via LinearInterface::add_cut_row
// (which also records the cut for low-memory replay).  Callers that
// also persist into SDDPCutManager invoke `SDDPMethod::store_cut`
// separately with the returned RowIndex — `store_cut` no longer
// re-records for replay to avoid double-registering.
RowIndex add_cut_row(PlanningLP& planning_lp,
                     SceneIndex scene_index,
                     PhaseIndex phase_index,
                     CutType cut_type,
                     const SparseRow& cut,
                     double eps)
{
  // Install the row FIRST, then release / re-floor α: `apply_alpha_floor`
  // derives α's column floor from `active_cuts()`, so it must already see
  // this cut.  The reverse order floored α from the PREVIOUS cuts only —
  // on a cell's first cut that is the `0` fallback, which overstates the
  // cost-to-go (and the LB) whenever it is negative (negative-cost
  // units, rebased FCFs) until a second cut arrives.
  const auto row = planning_lp.system(scene_index, phase_index)
                       .linear_interface()
                       .add_cut_row(cut, eps);
  if (cut_type == CutType::Optimality) {
    bound_alpha_for_cut(planning_lp, scene_index, phase_index, cut);
  }

  // ── Dual install on the aperture system ───────────────────────────────
  // When this cell has a backward-pass aperture system, the same cut must
  // also be installed there so the next backward step (which clones the
  // aperture LP) recurses with the updated value function.  The cut's
  // columns are in the forward LP's space; remap each to the aperture LP's
  // column via the uid-keyed state-variable registry (identity when the
  // aperture layout matches forward).  If any referenced column has no
  // aperture counterpart (reduced topology dropped a state var the cut
  // needs), skip the dual install with a warning rather than install a
  // malformed row.
  if (auto* ap_sys = planning_lp.aperture_system(scene_index, phase_index)) {
    const auto& sim = planning_lp.simulation();
    // forward col → aperture col for every state variable on this cell
    // (includes α, which is registered as a state var in both registries).
    std::vector<std::pair<ColIndex, ColIndex>> fwd2ap;
    for (const auto& [key, svar] :
         sim.state_variables(scene_index, phase_index, SystemKind::forward))
    {
      auto ap = sim.state_variable(StateVariable::Key {
          .scenario_uid = key.scenario_uid,
          .stage_uid = key.stage_uid,
          .uid = key.uid,
          .col_name = key.col_name,
          .class_name = key.class_name,
          .lp_key =
              {
                  .scene_index = scene_index,
                  .phase_index = phase_index,
                  .kind = SystemKind::aperture,
              },
      });
      if (ap) {
        fwd2ap.emplace_back(svar.col(), ap->get().col());
      }
    }

    SparseRow ap_cut = cut;
    ap_cut.cmap.clear();
    bool remapped_ok = true;
    ColIndex missing_col {unknown_index};
    for (const auto& [col, coeff] : cut.cmap) {
      const auto it =
          std::ranges::find(fwd2ap, col, &std::pair<ColIndex, ColIndex>::first);
      if (it == fwd2ap.end()) {
        remapped_ok = false;
        missing_col = col;
        break;
      }
      ap_cut.cmap.emplace(it->second, coeff);
    }

    if (remapped_ok) {
      std::ignore = ap_sys->linear_interface().add_cut_row(ap_cut, eps);
      if (cut_type == CutType::Optimality) {
        bound_alpha_for_cut(planning_lp,
                            scene_index,
                            phase_index,
                            ap_cut,
                            SystemKind::aperture);
      }
    } else {
      SPDLOG_WARN(
          "aperture dual cut-install skipped at (s{} p{}): cut references "
          "col {} with no aperture counterpart (cut_cols={}, fwd2ap={})",
          sim.uid_of(scene_index),
          sim.uid_of(phase_index),
          static_cast<int>(missing_col),
          cut.cmap.size(),
          fwd2ap.size());
    }
  }

  return row;
}

// Free-function implementation declared in <gtopt/sddp_types.hpp>.
// Batch `add_cut_row`: identical rows / records / aperture dual installs,
// with ONE α re-floor per batch (per LP) instead of one per cut.
RowIndex add_cut_rows(PlanningLP& planning_lp,
                      SceneIndex scene_index,
                      PhaseIndex phase_index,
                      CutType cut_type,
                      std::span<const SparseRow> cuts,
                      double eps)
{
  if (cuts.empty()) {
    return RowIndex {unknown_index};
  }
  if (cuts.size() == 1
      || alpha_floor_batch_mode() == AlphaFloorBatchMode::per_cut)
  {
    const auto first = add_cut_row(
        planning_lp, scene_index, phase_index, cut_type, cuts.front(), eps);
    for (const auto& cut : cuts.subspan(1)) {
      std::ignore = add_cut_row(
          planning_lp, scene_index, phase_index, cut_type, cut, eps);
    }
    return first;
  }

  // Forward LP: every row first (same order, same indices), then one
  // re-floor that sees them all in `active_cuts()`.
  auto& li = planning_lp.system(scene_index, phase_index).linear_interface();
  const auto first = li.add_cut_row(cuts.front(), eps);
  for (const auto& cut : cuts.subspan(1)) {
    std::ignore = li.add_cut_row(cut, eps);
  }
  if (cut_type == CutType::Optimality) {
    bound_alpha_for_cuts(planning_lp, scene_index, phase_index, cuts);
  }

  // Aperture LP dual install — see `add_cut_row` for the contract.  The
  // forward → aperture column map is the same for every cut of the batch.
  if (auto* ap_sys = planning_lp.aperture_system(scene_index, phase_index)) {
    const auto& sim = planning_lp.simulation();
    std::vector<std::pair<ColIndex, ColIndex>> fwd2ap;
    for (const auto& [key, svar] :
         sim.state_variables(scene_index, phase_index, SystemKind::forward))
    {
      auto ap = sim.state_variable(StateVariable::Key {
          .scenario_uid = key.scenario_uid,
          .stage_uid = key.stage_uid,
          .uid = key.uid,
          .col_name = key.col_name,
          .class_name = key.class_name,
          .lp_key =
              {
                  .scene_index = scene_index,
                  .phase_index = phase_index,
                  .kind = SystemKind::aperture,
              },
      });
      if (ap) {
        fwd2ap.emplace_back(svar.col(), ap->get().col());
      }
    }

    std::vector<SparseRow> ap_cuts;
    ap_cuts.reserve(cuts.size());
    for (const auto& cut : cuts) {
      SparseRow ap_cut = cut;
      ap_cut.cmap.clear();
      bool remapped_ok = true;
      ColIndex missing_col {unknown_index};
      for (const auto& [col, coeff] : cut.cmap) {
        const auto it = std::ranges::find(
            fwd2ap, col, &std::pair<ColIndex, ColIndex>::first);
        if (it == fwd2ap.end()) {
          remapped_ok = false;
          missing_col = col;
          break;
        }
        ap_cut.cmap.emplace(it->second, coeff);
      }
      if (!remapped_ok) {
        SPDLOG_WARN(
            "aperture dual cut-install skipped at (s{} p{}): cut references "
            "col {} with no aperture counterpart (cut_cols={}, fwd2ap={})",
            sim.uid_of(scene_index),
            sim.uid_of(phase_index),
            static_cast<int>(missing_col),
            cut.cmap.size(),
            fwd2ap.size());
        continue;
      }
      std::ignore = ap_sys->linear_interface().add_cut_row(ap_cut, eps);
      ap_cuts.push_back(std::move(ap_cut));
    }
    if (cut_type == CutType::Optimality) {
      bound_alpha_for_cuts(
          planning_lp, scene_index, phase_index, ap_cuts, SystemKind::aperture);
    }
  }

  return first;
}

void SDDPMethod::collect_state_variable_links(SceneIndex scene_index)
{
  const auto& sim = planning_lp().simulation();
  const auto& phases = sim.phases();
  const auto last_phase_index = sim.last_phase_index();

  auto& phase_states = m_scene_phase_states_[scene_index];

  // User-overridable FCF (piece 5 step 2c): when an active FutureCost element
  // carries `use_user_alpha`, the user-authored α `DecisionVariable` is the
  // backward-pass cost-to-go ESTIMATOR (the dynamic recourse column), NOT a
  // forward stock.  Like the built-in α it must be excluded from
  // `outgoing_links`, because the elastic filter relaxes each link's dependent
  // column with slacks — which would corrupt the α value function.  Resolve its
  // uid once; the false/empty path is byte-for-byte unchanged (a genuine
  // `UserStateVar` forward state — one that is NOT the active α — still enters
  // `outgoing_links` and shows up in the backward `links=N/M` count).
  const std::optional<Uid> user_alpha_uid_opt =
      gtopt::active_user_alpha_uid(planning_lp());

  // `elastic_cost_model`: `energy` (opt-in) = per-state money price
  // (α blend); `penalty` (default) = the uniform money price.
  const auto& popts = planning_lp().options();
  const bool elastic_energy_pricing = popts.elastic_cost_model_is_energy();
  // The energy value of every elastic slack: VOLL = max(1 USD/MWh, the
  // system VOLL) (`PlanningOptionsLP::elastic_voll`: the effective
  // `demand_fail_cost`, else the largest per-demand `Demand.fcost`; a
  // case without any VOLL, e.g. hard demand with `demand_fail_cost: 0`,
  // uses the 1 USD/MWh fallback price, so the
  // slacks and the elastic cuts never lose their cost).
  // `state_violation_cost`, the element `scost` and `elastic_energy_value` are
  // NOT used.
  const double energy_value = popts.elastic_voll();
  const auto scenario_probability = [&sim](ScenarioUid uid) -> double
  {
    for (const auto& sc : sim.scenarios()) {
      if (sc.uid() == uid) {
        return sc.probability_factor();
      }
    }
    return 1.0;
  };

  // (class, uid) of the states already reported with a non-positive
  // energy cost (once per element, scene 0 only: every scene shares them).
  std::set<std::pair<std::string, Uid>> nonpositive_reported;
  const bool elastic_value_cuts =
      m_options_.aperture_failure_value == ApertureFailureValue::elastic;
  for (auto&& [phase_index, _ph] : enumerate<PhaseIndex>(phases)) {
    // `setup_honours_stop`: the setup is being cancelled.
    if (setup_stop_requested()) {
      return;
    }
    // The last phase produces no outgoing state-variable links to a
    // next phase (there is no next phase), so there is nothing to
    // collect and we break.  Incidentally this also avoids touching
    // the last phase's backend — which, under low_memory modes, is
    // still released at this point because `initialize_alpha_variables`
    // only added alpha (and thus only reconstructed) for non-last
    // phases — but the real reason is structural.
    if (phase_index == last_phase_index) {
      break;
    }

    auto& state = phase_states[phase_index];

    // Read column bounds from the source phase LP
    const auto& src_li =
        planning_lp().system(scene_index, phase_index).linear_interface();
    const auto col_lo = src_li.get_col_low_raw();
    const auto col_hi = src_li.get_col_upp_raw();
    // An open bound is ±inf in the link: raw, it is the solver's infinity
    // (1e20, 1e30), which times the column scale looks like a finite box.
    const auto box_low = [&](ColIndex col, double scale)
    {
      return src_li.is_neg_inf(col_lo[col])
          ? -std::numeric_limits<double>::infinity()
          : col_lo[col] * scale;
    };
    const auto box_upp = [&](ColIndex col, double scale)
    {
      return src_li.is_pos_inf(col_hi[col])
          ? std::numeric_limits<double>::infinity()
          : col_hi[col] * scale;
    };
    const auto scale_obj = src_li.scale_objective();

    const auto next_phase_index = next(phase_index);

    // Energy pricing of the elastic slacks (`elastic_cost_model = energy`,
    // opt-in): cost_factor(probability, discount) of the TARGET phase
    // (the slacks live there), the same folding as every objective
    // coefficient (CostHelper::cost_factor), over scale_objective.
    const auto& target_stages = phases[next_phase_index].stages();
    const double target_discount =
        target_stages.empty() ? 1.0 : target_stages.front().discount_factor();
    const bool energy_pricing = elastic_energy_pricing;

    for (const auto& [key, svar] :
         sim.state_variables(scene_index, phase_index))
    {
      // Defensive skip: α is registered as a state variable for CSV/JSON
      // I/O uniformity, but it is a BACKWARD-propagating variable (the
      // future-cost estimator populated by backward-pass cuts), not a
      // forward state like reservoir energy.  It must never enter
      // `outgoing_links`, because the elastic filter relaxes each link's
      // dependent column with slack variables — and we explicitly don't
      // want slacks on α.  In practice α has no `dependent_variables()`
      // entry (`register_alpha_variables` doesn't set one), so this
      // skip is also a no-op by construction — kept explicit to protect
      // against a future change that might add cross-phase α linking.
      // α is registered with class_name = sddp_alpha_lp_class.
      // LPClassName's operator== compares the underlying full_name,
      // so value-compare works against either another LPClassName
      // or (via implicit conversion) a string_view.
      if (key.class_name == sddp_alpha_lp_class) {
        continue;
      }

      // Skip the USER α (dynamic AmplFutureCost, piece 5 step 2c) for the same
      // reason as the built-in α above: it is the cost-to-go estimator the
      // backward pass cuts over, NOT a forward stock with elastic slacks.  Only
      // the ACTIVE user α (matching uid + the dedicated `UserStateVar` class)
      // is skipped — any other `UserStateVar` forward state still enters
      // `outgoing_links`.  Guard false when `use_user_alpha` is unset → default
      // path unchanged.
      if (user_alpha_uid_opt
          && key.class_name == DecisionVariableLP::StateClassName
          && key.uid == *user_alpha_uid_opt)
      {
        continue;
      }

      double link_elastic_cost = 0.0;
      double link_elastic_cost_ref = 0.0;
      // `forward_accept_elastic`: the accepted repair invents state
      // energy, priced as unserved energy (elastic_voll × factor).
      const double link_accept_cost = m_options_.forward_accept_price
          * svar.energy_equivalent_factor()
          * CostHelper::cost_factor(scenario_probability(key.scenario_uid),
                                    target_discount)
          / scale_obj;
      // THE elastic slack price of the state (`StateVarLink::value_cost`,
      // `elastic_value_price`), used by every elastic clone — Phase-1
      // filters and the elastic value cut — whatever
      // `elastic_cost_model` is: energy valued at VOLL, in money.
      //   value_cost     = E [$/MWh] × |factor_i| [MWh/unit] × cf
      //   value_cost_ref = E [$/MWh] × cf            (one MWh at VOLL)
      //   E  = elastic_voll() = max(1, system_voll()) [USD/MWh] > 0
      //   cf = probability × discount of the TARGET phase
      // in PHYSICAL objective units per physical state unit — the units
      // of SparseCol::cost, which add_col_disposable divides by
      // scale_objective: NOT ÷ scale_obj here, or it would be divided
      // twice.  cf is the folding of every objective coefficient of the
      // target phase LP (CostHelper::cost_factor with this scene's
      // scenario probability), which the aperture clones inherit.
      // A state without an energy conversion (factor 0: rights, flow
      // states, decision variables) keeps 0 and is priced at the mean
      // value_cost of the phase's energy states (else E × cf per unit).
      double link_value_cost = 0.0;
      double link_value_cost_ref = 0.0;
      const bool link_direct_price = svar.elastic_unit_cost() > 0.0
          && std::isfinite(svar.elastic_unit_cost());
      if (energy_value > 0.0) {
        const double cf = CostHelper::cost_factor(
            scenario_probability(key.scenario_uid), target_discount);
        const double factor = svar.energy_equivalent_factor();
        link_value_cost_ref = energy_value * cf;
        if (factor != 0.0 && std::isfinite(factor)) {
          link_value_cost = energy_value * std::abs(factor) * cf;
        }
        // A direct money price (`capainst`: the investment cost of one
        // MW as the LP books it in its stage) replaces VOLL × factor.
        if (link_direct_price) {
          link_value_cost = svar.elastic_unit_cost();
        }
        // `elastic_cost_model = energy` marker (α blend); the legacy
        // normalised pair (÷ scale_obj) is kept for diagnostics.
        if (energy_pricing) {
          link_elastic_cost = factor * energy_value * cf / scale_obj;
          link_elastic_cost_ref = energy_value * cf / scale_obj;
        }
        // Each state whose energy factor is not positive is reported
        // once, when its price matters (energy model or value cuts).
        // Non-relaxable states (`elastic_relax` false) never get a slack.
        if ((energy_pricing || elastic_value_cuts) && !(factor > 0.0)
            && svar.elastic_relax() && !link_direct_price
            && scene_index == SceneIndex {0}
            && nonpositive_reported
                   .emplace(std::string(key.class_name.full_name()), key.uid)
                   .second)
        {
          SPDLOG_WARN(
              "SDDP elastic price: state {}:{} ({}) has a non-positive "
              "energy_equivalent_factor {:.6g}; its elastic slack is "
              "priced at {}",
              key.class_name.full_name(),
              key.uid,
              sim.lookup_ampl_element_name(key.class_name, key.uid),
              factor,
              (link_value_cost > 0.0)
                  ? std::string_view {"VOLL x |factor|"}
                  : std::string_view {"the mean VOLL price of the phase's "
                                      "energy states (no energy "
                                      "conversion)"});
        }
      }

      for (const auto& dep : svar.dependent_variables()) {
        if (dep.phase_index() != next_phase_index
            || dep.scene_index() != scene_index)
        {
          continue;
        }

        // `source_low` / `source_upp` are documented as *physical*
        // bounds (see `StateVarLink` in benders_cut.hpp), so scale by
        // `var_scale` at capture time.  The `relax_fixed_state_variable`
        // consumer then applies them via the physical setter
        // `set_col_low` / `set_col_upp`, which divides by the dependent
        // column's own `col_scale` — scale-agnostic across phases even
        // when `var_scale(source) != col_scale(dependent)`.
        const double svar_scale = svar.var_scale();
        // Effective LP-to-physical scale on the source column: includes
        // any ruiz-added factor on top of the user's var_scale.  Used to
        // lift raw LP bounds `col_lo/col_hi` into physical units; using
        // `svar_scale` alone undercounts the ruiz factor and the cut-
        // RHS clamp then kicks in at the wrong physical boundary.
        const double src_col_scale = src_li.get_col_scale(svar.col());
        // Reverse-lookup human-readable element name for diagnostic
        // logs (e.g. "Reservoir:LMAULE:efin" instead of
        // "Reservoir:1:efin").  The map itself is populated once at
        // `SystemLP` construction via `register_all_ampl_element_names`;
        // by the time SDDP solve runs it is read-only and safe for
        // the linear scan.  `lookup_ampl_element_name` handles the
        // PascalCase/snake_case mismatch internally (the StateVariable
        // key stores class_name in PascalCase while the AMPL registry
        // uses snake_case).  Empty string_view when the element has
        // no registered AMPL name (test fixtures, plain JSON without
        // the `name:` field) — diagnostic logs then fall back to
        // numeric uid.
        const auto element_name =
            sim.lookup_ampl_element_name(key.class_name, key.uid);
        state.outgoing_links.push_back(StateVarLink {
            .source_col = svar.col(),
            .dependent_col = dep.col(),
            .source_phase_index = phase_index,
            .target_phase_index = dep.phase_index(),
            .source_low = box_low(svar.col(), src_col_scale),
            .source_upp = box_upp(svar.col(), src_col_scale),
            .var_scale = svar_scale,
            .elastic_cost = link_elastic_cost,
            .elastic_cost_ref = link_elastic_cost_ref,
            .value_cost = link_value_cost,
            .value_cost_ref = link_value_cost_ref,
            .direct_price = link_direct_price,
            .accept_cost = link_accept_cost,
            // Raw pointer into the simulation's state-variable registry
            // (flat_map, stable for the full solver lifetime — same
            // lifetime that already couples source and dependent LP cols).
            .state_var = &svar,
            // Identity for diagnostic logs (e.g. "Reservoir:LMAULE:efin"
            // when `name` is resolved, falls back to "Reservoir:8:efin").
            .class_name = key.class_name,
            .col_name = key.col_name,
            .uid = key.uid,
            .scenario_uid = key.scenario_uid,
            .stage_uid = key.stage_uid,
            .name = element_name,
        });
      }
    }

    // Coverage audit: one TRACE line per (scene, phase) with both
    // counts shown side-by-side.  Readers grep for `(N/M)` where N !=
    // M to spot skip-ahead couplings or — more importantly — state
    // variables that were registered but have no dependent link in
    // the next phase, which would silently defeat the elastic filter.
    SPDLOG_TRACE(
        "SDDP: scene {} phase {} outgoing state-variable links: {}/{} "
        "(links/registered state vars)",
        scene_index,
        phase_index,
        state.outgoing_links.size(),
        sim.state_variables(scene_index, phase_index).size());

    // Low-memory: reading the column bounds above reconstructed the
    // backend; `col_lo` / `col_hi` are not used past this point, so drop
    // it again (see `register_alpha_variables`).  No-op under `off`.
    if (m_options_.release_after_alpha) {
      auto& sys = planning_lp().system(scene_index, phase_index);
      sys.release_backend();
      sys.linear_interface().park_released_cell();
    }
  }
}

std::vector<uint8_t> SDDPMethod::scan_phase_objective_signs(
    SceneIndex scene_index, std::string& first_negative)
{
  const auto& sim = planning_lp().simulation();
  const auto num_phases = sim.phase_count();
  std::vector<uint8_t> signs(static_cast<std::size_t>(num_phases), 1);

  // Describe the first cell that breaks the proof (one INFO line names
  // its lowest term, so a modeller sees what keeps α at the box min).
  const auto check = [&](const LinearInterface& li,
                         PhaseIndex phase_index,
                         std::span<const double> obj,
                         std::span<const double> low,
                         std::span<const double> upp,
                         std::span<const ColIndex> skip,
                         double constant)
  {
    if (objective_terms_nonnegative(obj, low, upp, skip, constant)) {
      return true;
    }
    if (first_negative.empty()) {
      const auto m = objective_box_minimum(obj, low, upp, skip, constant);
      std::string term = "-";
      if (m.most_negative) {
        const auto j = static_cast<std::size_t>(*m.most_negative);
        const auto* label = li.col_label_at(*m.most_negative);
        term = (label != nullptr) ? std::format("{}:{}:{}",
                                                label->class_name,
                                                label->variable_uid,
                                                label->variable_name)
                                  : std::format("col {}", j);
        term += std::format(
            " (cost {:.6g}, bounds [{:.6g}, {:.6g}])", obj[j], low[j], upp[j]);
      }
      first_negative = std::format(
          "phase {}: objective box minimum {:.6g} (raw), lowest term {}",
          sim.uid_of(phase_index),
          m.value,
          term);
    }
    return false;
  };

  // One cell: the live backend when loaded, else the decompressed flat
  // snapshot, else a reconstruct that is released again (low memory:
  // one cell live at a time, as `collect_state_variable_links` does).
  const auto cell_nonnegative =
      [&](SystemLP& sys, PhaseIndex phase_index, SystemKind kind)
  {
    auto& li = sys.linear_interface();
    std::vector<ColIndex> skip;
    for (const auto& [col, uid] :
         alpha_cols_on_cell(sim, scene_index, phase_index, kind))
    {
      skip.push_back(col);
    }
    if (li.is_backend_released()) {
      if (const auto* flat = li.flat_lp_snapshot(); flat != nullptr) {
        // The snapshot holds the structural columns only (α and the
        // other dynamic columns come after it).
        return check(li,
                     phase_index,
                     flat->objval,
                     flat->collb,
                     flat->colub,
                     skip,
                     flat->obj_constant_raw);
      }
      const bool ok = check(li,
                            phase_index,
                            li.get_obj_coeff(),
                            li.get_col_low_raw(),
                            li.get_col_upp_raw(),
                            skip,
                            li.get_obj_constant_raw());
      sys.release_backend();
      li.intern_cell_scales();
      return ok;
    }
    return check(li,
                 phase_index,
                 li.get_obj_coeff(),
                 li.get_col_low_raw(),
                 li.get_col_upp_raw(),
                 skip,
                 li.get_obj_constant_raw());
  };

  // Phase 0: no α depends on it, so it is not scanned.
  for (const auto phase_index : iota_range<PhaseIndex>(1, num_phases)) {
    if (setup_stop_requested()) {
      return {};
    }
    bool ok = cell_nonnegative(planning_lp().system(scene_index, phase_index),
                               phase_index,
                               SystemKind::forward);
    if (auto* ap_sys = planning_lp().aperture_system(scene_index, phase_index);
        ok && ap_sys != nullptr)
    {
      ok = cell_nonnegative(*ap_sys, phase_index, SystemKind::aperture);
    }
    signs[to_size(phase_index)] = ok ? 1 : 0;
  }
  return signs;
}

void SDDPMethod::prove_future_cost_nonnegative(
    std::span<const std::vector<uint8_t>> scene_phase_signs,
    std::span<const std::string> scene_first_negative)
{
  planning_lp().set_future_cost_nonnegative({});
  // The proof is computed in every mode (the reported lower bound reads
  // it); only `auto` uses it for the alpha floor, and only `auto` logs it.
  const bool floor_uses_proof = planning_lp().options().sddp_alpha_floor_mode()
      == AlphaFloorMode::auto_nonneg;
  const auto& sim = planning_lp().simulation();
  const auto n = static_cast<std::size_t>(sim.phase_count());
  if (n < 2) {
    return;  // a single phase has no α to floor
  }

  // The terminal α (last phase) is the FutureCost / boundary-cut value,
  // which may be negative (mean-shift rebase, post-horizon surplus), and a
  // user-authored α may be negative by construction: no proof then.
  std::string reason;
  if (!m_options_.boundary_cuts_file.empty()) {
    reason = "a terminal FutureCost / boundary-cut file is configured";
  } else if (has_active_use_user_alpha(planning_lp())) {
    reason = "a user-authored future-cost alpha (use_user_alpha) is active";
  }

  // stage_ok[q]: every objective term of phase q is >= 0 in every scene.
  std::vector<uint8_t> stage_ok(n, 1);
  for (const auto& signs : scene_phase_signs) {
    if (signs.size() != n) {
      std::ranges::fill(stage_ok, uint8_t {0});  // scan incomplete
      break;
    }
    for (std::size_t q = 0; q < n; ++q) {
      stage_ok[q] = static_cast<uint8_t>(stage_ok[q] & signs[q]);
    }
  }

  // flags[p] = AND of stage_ok[q] over q > p; the terminal α is never
  // floored at 0 (it IS the terminal value, see above).
  std::vector<uint8_t> flags(n, 0);
  std::optional<std::size_t> last_negative;
  if (reason.empty()) {
    bool later_ok = true;
    for (std::size_t p = n; p-- > 0;) {
      flags[p] = (p + 1 < n && later_ok) ? 1 : 0;
      if (stage_ok[p] == 0U && p > 0 && !last_negative) {
        last_negative = p;
      }
      later_ok = later_ok && (p == 0 || stage_ok[p] != 0U);
    }
  }
  const auto n_proven =
      static_cast<std::size_t>(std::ranges::count(flags, uint8_t {1}));
  planning_lp().set_future_cost_nonnegative(std::move(flags));

  if (!floor_uses_proof) {
    SPDLOG_DEBUG(
        "SDDP: future cost proven >= 0 on {} of {} non-terminal phases "
        "(alpha_floor_mode = box_min: not used for the alpha floor)",
        n_proven,
        n - 1);
    return;
  }
  if (!reason.empty()) {
    SPDLOG_INFO(
        "SDDP: alpha_floor_mode=auto: the alpha floor is the cut box "
        "minimum (not clamped at 0): {}",
        reason);
  } else if (last_negative) {
    const auto it = std::ranges::find_if(
        scene_first_negative, [](const std::string& d) { return !d.empty(); });
    SPDLOG_INFO(
        "SDDP: alpha_floor_mode=auto: the objective of phase {} can be "
        "negative on its column box (negative cost, reward or a priced "
        "column with a negative bound; {}): alpha floored at max(0, cut "
        "box minimum) on {} of {} phases, at the cut box minimum before "
        "phase {}",
        sim.uid_of(PhaseIndex {static_cast<Index>(*last_negative)}),
        it != scene_first_negative.end() ? std::string_view {*it}
                                         : std::string_view {"?"},
        n_proven,
        n - 1,
        sim.uid_of(PhaseIndex {static_cast<Index>(*last_negative)}));
  } else {
    SPDLOG_INFO(
        "SDDP: alpha_floor_mode=auto: the future cost is provably >= 0 "
        "(every later phase objective >= 0 on its column box): alpha "
        "floored at max(0, cut "
        "box minimum) on all {} non-terminal phases",
        n_proven);
  }
}

void SDDPMethod::capture_state_variable_values(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    const ScaledView& col_sol_phys,
    std::span<const double> reduced_costs) const noexcept
{
  const auto& sim = planning_lp().simulation();
  const auto& li =
      planning_lp().system(scene_index, phase_index).linear_interface();

  // 0. (A3 sync 2026-04-30) Refresh each state-variable's cached
  //    `m_var_scale_` from the authoritative
  //    `LinearInterface::get_col_scale(col())`.  At StateVariable
  //    construction time only the user-set var_scale is available
  //    (LP not yet flattened), but ruiz equilibration may have
  //    multiplied an additional `ruiz_factor` into m_scaling_.col_scales
  //    later.  Without this sync, `state_var.var_scale()` returns
  //    the pre-equilibration value while `LinearInterface::get_col_cost()`
  //    divides by the post-equilibration value — the two cut
  //    construction overloads (overload 1 reads via state_var,
  //    overload 2 reads via LI's ScaledView) would then compute
  //    different `rc_phys` for the same column under ruiz mode.
  //    Cheap (one assignment per state variable per forward solve).
  for (const auto& [key, svar] : sim.state_variables(scene_index, phase_index))
  {
    const auto col = svar.col();
    if (col < li.numcols_as_index()) {
      svar.set_var_scale(li.get_col_scale(col));
    }
  }

  // 1. Always write col_sol for every state variable in THIS phase.
  //    Consumed by the next phase's propagate_trial_values().
  //    col_sol_phys is physical (and clamped to physical bounds when
  //    the last solve was optimal).  Recover the clean raw value via
  //    `phys / var_scale` — one division on an already-clean number,
  //    so it can't re-introduce the bound violation that clamping at
  //    physical removed.  Uses the post-step-0 sync'd var_scale.
  //
  //    Also capture each state variable's OWN reduced cost from THIS
  //    phase's rc span (`svar.col()` indexes this phase's LP) into
  //    `source_reduced_cost` — the PLP elastic cost policy
  //    (`ElasticCostPolicy::Model::plp_unit_rc_tilt`) prices the
  //    next phase's elastic slack pair with a `0.01 × rc(t−1)` tilt,
  //    and this is the only point where the source phase's rc is hot
  //    (before `release_backend`).  Distinct from step 2 below, which
  //    writes the DEPENDENT column's rc (optimality-cut input).
  const auto ncols = col_index_size(col_sol_phys);
  const auto nrc = col_index_size(reduced_costs);
  for (const auto& [key, svar] : sim.state_variables(scene_index, phase_index))
  {
    const auto col = svar.col();
    if (col < ncols) {
      const double phys = col_sol_phys[col];
      const double vs = svar.var_scale();
      svar.set_col_sol((vs != 0.0) ? phys / vs : phys);
    }
    if (col < nrc) {
      svar.set_source_reduced_cost(reduced_costs[col]);
    }
  }

  // 2. Write per-link reduced_cost onto the *source* state variables
  //    in the previous phase (whose outgoing_links have dependent_col
  //    in THIS phase's LP).  No previous phase on phase 0.
  if (!phase_index) {
    return;
  }
  const auto prev_phase_index = previous(phase_index);
  const auto& prev_state = m_scene_phase_states_[scene_index][prev_phase_index];

  for (const auto& link : prev_state.outgoing_links) {
    if (link.state_var == nullptr) {
      continue;
    }
    const auto dep = link.dependent_col;
    if (dep < col_index_size(reduced_costs)) {
      // Record the rc together with the DEPENDENT column's own scale:
      // under ruiz equilibration it differs from the source column's
      // `var_scale()` (synced in step 0), and dividing the dependent
      // rc by the source scale skewed every optimality-cut slope by
      // s_dep / s_src (LB > UB).
      link.state_var->set_reduced_cost(reduced_costs[dep],
                                       li.get_col_scale(dep));
    }
  }
}

// ── Elastic filter via LP clone (PLP pattern) ───────────────────────────────

std::optional<SDDPMethod::ElasticResult> SDDPMethod::elastic_solve(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    const SolverOptions& opts,
    std::optional<ElasticFilterMode> mode)
{
  const auto elastic_mode = mode.value_or(m_options_.elastic_filter_mode);
  if (!phase_index) {
    return std::nullopt;
  }

  const auto& li =
      planning_lp().system(scene_index, phase_index).linear_interface();
  const auto prev_phase_index = previous(phase_index);
  const auto& prev_state = m_scene_phase_states_[scene_index][prev_phase_index];

  // Delegate to BendersCut member (uses work pool when set).
  auto elastic_opts = opts;
  // Crossover MUST stay enabled: the feasibility-cut builder reads
  // row duals (`get_row_price()`) off the fixing equations to
  // compute elastic-dual coefficients for the classical Benders fcut
  // (PLP / Birge-Louveaux convention).  Barrier solutions without
  // crossover produce interior-point multipliers that are noisy and
  // non-vertex — they cannot be used as cut coefficients.  The crossover
  // step converts to a vertex optimum where row duals are well-
  // defined and α-free fcuts have non-trivial state coefficients.
  elastic_opts.crossover = CrossoverMode::primal;
  // `elastic_algorithm`: the clone's algorithm,
  // independent of the forward pass by default (dual simplex: exact
  // vertex duals; barrier locates a tiny V only to its tolerance).
  elastic_opts.algorithm =
      resolve_elastic_algorithm(m_options_.elastic_algorithm, opts.algorithm);

  // Scale the elastic penalty by cost_factor so it is consistent with all
  // other LP objective coefficients that go through stage_ecost / cost_factor.
  // The per-variable physical-unit scaling (var_scale) is applied inside
  // relax_fixed_state_variable() using each link's var_scale field.
  //
  // Slack-cost scaling: multiplying the slack cost by the target
  // phase's discount factor puts each slack on the same economic
  // footing as dispatch costs at that phase, so the elastic objective
  // is the "discounted cost of violating the state pin".  A flat unit
  // cost (Chinneck's pure-feasibility convention) made every α-free
  // fcut a tiny hyperplane with no future-cost signal and stalled
  // plp_2_years (phases 13-25 thrashing through 100 backtracks).
  const auto scale_obj = li.scale_objective();
  const auto& target_phase = planning_lp().simulation().phases()[phase_index];
  const double phase_discount = target_phase.stages().empty()
      ? 1.0
      : target_phase.stages().front().discount_factor();
  // Slack-cost base matches PLP's Chinneck Phase-1 convention:
  // `osicallsc.cpp:658` passes obj=1.0 flat to every slack when
  // `objs == nullptr` (PLP's AgrElastici call site at
  // `plp-agrespd.f:673`).  gtopt's `relax_fixed_state_variable`
  // prices each slack at `penalty` (no `× var_scale`, no
  // `/ scale_obj`), so with `elastic_penalty = 1.0` (default) the
  // cloned LP's slack obj equals `phase_discount ≈ 1.0` — exactly
  // PLP's raw unit cost.  `phase_discount` stays as gtopt-local
  // economic weighting so the slack stays commensurate with
  // dispatch cost at the target phase.
  const auto scaled_penalty = m_options_.elastic_penalty * phase_discount;

  // PLP-exact (state_repair) mode prices the slack pair
  // per-direction: unit costs with the `0.01 × rc(source col, prev
  // basis)` tilt toward the cheapest reservoir (`plp-agrespd.f`
  // AgrElastici) — NO dep_scale_phys, NO phase_discount,
  // `scaled_penalty` unused.  `scale_obj` lifts the stored raw rc to
  // the LP-folded "physical" convention inside the policy.
  // elastic_recursive prices both directions flat at 1.0 (the review's
  // eᵀy⁺ + eᵀy⁻ — no tilt).
  ElasticCostPolicy cost_policy {};
  // `elastic_energy_alpha` / `elastic_base_cost`: energy-priced slacks
  // cost (1 − α) · base + α · w (α = 1: pure energy, α = 0: uniform).
  cost_policy.energy_alpha = m_options_.elastic_energy_alpha;
  cost_policy.base_cost = m_options_.elastic_base_cost.value_or(
      mean_value_energy_weight(prev_state.outgoing_links));
  if (m_options_.elastic_energy_alpha < 1.0
      && !m_elastic_base_logged_.exchange(true))
  {
    SPDLOG_INFO(
        "SDDP elastic price: (1 - {:.4g}) x base {:.6g} + {:.4g} x energy "
        "weight ({}; first at s{} p{})",
        m_options_.elastic_energy_alpha,
        cost_policy.base_cost,
        m_options_.elastic_energy_alpha,
        m_options_.elastic_base_cost.has_value()
            ? "elastic_base_cost"
            : "base = mean energy weight of the phase's elastic states",
        uid_of(scene_index),
        uid_of(phase_index));
  }
  SPDLOG_DEBUG("SDDP elastic [s{} p{}]: alpha {:.4g} base_cost {:.6g}",
               uid_of(scene_index),
               uid_of(phase_index),
               cost_policy.energy_alpha,
               cost_policy.base_cost);
  if (elastic_mode == ElasticFilterMode::state_repair) {
    cost_policy.model = ElasticCostPolicy::Model::plp_unit_rc_tilt;
    cost_policy.scale_objective = scale_obj;
  } else if (elastic_mode == ElasticFilterMode::elastic_recursive) {
    cost_policy.model = ElasticCostPolicy::Model::unit;
  }
  // Box-edge nudge (`fcut_strip_edge_duals`): a trial parked exactly on
  // its emin / emax gets a degenerate fixing-row dual that prices it in
  // the cut although moving it repairs nothing.  Not under state_repair
  // (PLP AgrElastici parity).
  if (m_options_.fcut_strip_edge_duals
      && elastic_mode != ElasticFilterMode::state_repair)
  {
    using enum FcutEdgeDualMode;
    const auto edge_mode = m_options_.fcut_edge_dual_mode;
    // Every mode but `off`: slacks without trial-dependent caps (the
    // dependent column's box already bounds the state).  A binding cap
    // prices the cap instead of the state: |σ| > c and a cut that may
    // not cut its own trial (review G1).
    cost_policy.uncapped_slacks = edge_mode != off;
    // Exact: free the redundant box bound of an edge
    // state in the clone (its reduced cost is the degenerate part of
    // the dual); no nudge, no extra solve.
    cost_policy.edge_free_bound = edge_mode == free_bound;
    // Exact post-process: σ − rc(dep) with the corrected intercept.
    cost_policy.edge_rc_strip = edge_mode == rc_strip || edge_mode == both;
    if (edge_mode == nudge || edge_mode == both) {
      cost_policy.edge_nudge = kElasticEdgeNudge;
      // Consumed-nudge shrink (`fcut_edge_nudge_shrink`): a repair
      // smaller than the nudge is re-solved inside the box with a
      // uniform floored nudge instead of at the edge.
      // κ < 0.5: the separation guarantee is (1 − 2κ)·V.
      cost_policy.edge_nudge_shrink =
          std::clamp(m_options_.fcut_edge_nudge_shrink, 0.0, 0.45);
    }
    // Installed-fcut slack price (`fcut_slack_cost_factor`, default 2;
    // 1 = legacy tie with the state slack).  A non-positive value would
    // make the cut rows free to relax: fall back to the legacy 1.
    cost_policy.fcut_z_factor = m_options_.fcut_slack_cost_factor > 0.0
        ? m_options_.fcut_slack_cost_factor
        : 1.0;
  }

  // `elastic_second_pass`: re-solve the clone warm
  // from pass 1 and read the cut's duals / V from that vertex.
  cost_policy.second_pass =
      elastic_second_pass_algorithm(m_options_.elastic_second_pass);

  // elastic_recursive: enumerate the feasibility-cut rows already
  // installed in THIS phase's LP so `elastic_filter_solve` can relax
  // each one with a `+z_r` slack in the clone (Füllner–Rebennack
  // §17.2 `+ I z`).  The cut store is the authoritative registry:
  // every fcut install path (fcut / mcut / plpcut / frcut + loaded
  // feasibility cuts) routes through `store_cut(CutType::Feasibility)`
  // and `StoredCut::row` is kept in sync by the rollback / forget
  // row-shift bookkeeping.  Feasibility cuts are never cut-shared
  // (scene-local by design), so the scene's own store is complete.
  std::vector<RowIndex> fcut_rows;
  if (elastic_mode == ElasticFilterMode::elastic_recursive) {
    const auto phase_uid = uid_of(phase_index);
    bool has_ocuts = false;
    for (const auto& sc : m_cut_store_.at(scene_index)) {
      if (sc.type == CutType::Feasibility && sc.phase_uid == phase_uid) {
        fcut_rows.push_back(sc.row);
      } else if (sc.type == CutType::Optimality && sc.phase_uid == phase_uid) {
        has_ocuts = true;
      }
    }
    // An α still pinned above (bootstrap [0, 0]) with optimality cuts
    // installed would turn those cuts into hard rows on the states: the
    // clone's V, and the fcut, would then include future-cost
    // infeasibility that no state change of a feasible master can avoid
    // (review G7). bound_alpha frees α with its first
    // cut; this guards that invariant.
    if (has_ocuts) {
      const auto upp = li.get_col_upp_raw();
      for (const auto& [col, uid] : alpha_cols_on_cell(
               planning_lp().simulation(), scene_index, phase_index))
      {
        if (!li.is_pos_inf(upp[col])) {
          SPDLOG_WARN(
              "SDDP elastic [s{} p{}]: future-cost column {} is bounded "
              "above ({:.6g}) with optimality cuts installed — the "
              "elastic feasibility cut may be invalid",
              uid_of(scene_index),
              uid_of(phase_index),
              uid,
              upp[col]);
        }
      }
    }
  }

  // Chinneck IIS mode runs an extra re-solve to filter non-essential
  // relaxed bounds before cut construction.  Other modes use the regular
  // elastic filter (cuts may be averaged via build_multi_cuts at the
  // call site).
  auto result = (elastic_mode == ElasticFilterMode::chinneck)
      ? chinneck_filter_solve(
            li, prev_state.outgoing_links, scaled_penalty, elastic_opts)
      : m_benders_cut_.elastic_filter_solve(li,
                                            prev_state.outgoing_links,
                                            scaled_penalty,
                                            elastic_opts,
                                            cost_policy,
                                            fcut_rows);

  if (result.has_value()) {
    // The clone's solve activity (resolve, fallbacks, kappa, wall
    // time) lives on the clone's own SolverStats.  Fold it back into
    // the owning system so the end-of-run aggregate reflects the true
    // backend workload, including elastic retries.
    planning_lp()
        .system(scene_index, phase_index)
        .merge_solver_stats(result->clone.solver_stats());

    SPDLOG_TRACE(
        "SDDP elastic: scene {} phase {} solved via clone "
        "(obj={:.4f})",
        scene_index,
        phase_index,
        result->clone.get_obj_value());
  }

  return result;
}

}  // namespace gtopt
