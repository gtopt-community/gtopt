/**
 * @file      sddp_cut_sharing.cpp
 * @brief     SDDP cut sharing across scenes — implementation
 * @date      2026-03-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Only the `multicut` broadcast survives here: the legacy `accumulate`,
 * `broadcast_mean` (alias `expected`), and `max` branches were REMOVED
 * 2026-07-08 — all three broadcast onto the destination scene's own α
 * and are mathematically invalid for distinct sample paths (verdicts in
 * `docs/formulation/sddp-cut-validity.md` §7; history in
 * `docs/analysis/investigations/sddp/sddp_cut_sharing_fix_plan_2026-04-30.md`
 * and git).
 *
 * `markov` (2026-07-08, opt-in) reuses the same broadcast mechanics
 * unchanged: the destination column is baked into the cut row (scene
 * S's cut references `varphi_{m(S)}` — the Markov-state column — set up
 * by the backward-pass retarget), so the per-destination install below
 * needs no mode-specific routing.  See
 * `docs/formulation/sddp-markov.md` §6.
 */

#include <tuple>
#include <utility>

#include <gtopt/benders_cut.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

void share_cuts_for_phase(
    PhaseIndex phase_index,
    const StrongIndexVector<SceneIndex, std::vector<SparseRow>>& scene_cuts,
    CutSharingMode mode,
    PlanningLP& planning,
    IterationIndex iteration_index,
    std::span<const int> scene_groups)
{
  const auto num_scenes = planning.simulation().scene_count();

  if (num_scenes <= 1 || mode == CutSharingMode::none) {
    return;
  }

  const auto& sim = planning.simulation();
  const auto phase_uid = sim.uid_of(phase_index);

  // Stamp ``row`` with class_name/constraint_name and a per-scene
  // context built from the destination scene's UID and a per-cut
  // ``extra`` discriminator.  This is intentionally per-scene
  // (called inside the destination loop) because the same row is
  // replicated across scenes, and each destination LP needs a label
  // that is unique within ITS OWN row table.  The ``extra`` field
  // disambiguates cuts that share (scene, phase, iter) — required
  // because the multicut broadcast installs every source cut on every
  // scene-LP, so a single iteration lands N cuts that would otherwise
  // collide on metadata.  Using SceneUid{} (= unknown_uid) would
  // collide on the first cut shared this iteration — see
  // ``make_iteration_context``'s precondition checks.
  //
  // Hot-start / cascade safety: this ``extra`` only travels through
  // the in-memory LP row label and the ``m_active_cuts_`` low-memory
  // replay buffer (``LinearInterface::record_cut_row``).  Saved cut
  // files (``save_cuts_parquet``) iterate
  // ``SDDPCutManager::m_scene_cuts_``, which is populated exclusively
  // by ``SDDPCutManager::store_cut`` (backward-pass optimality and
  // feasibility cuts).  ``share_cuts_for_phase`` never calls
  // ``store_cut``, so the broadcast rows minted here — and their
  // ``extra`` discriminators — are never persisted to the cut file.
  //
  // Cascade level handoff (``cascade_method.cpp``): each level
  // saves only ``current_solver->stored_cuts()`` (=
  // ``m_cut_store_.build_combined_cuts``), then drops the LP +
  // solver + ``m_active_cuts_`` buffer before the next level
  // allocates a fresh LP.  Level N+1 rebuilds its own broadcast
  // share rows from scratch during its iterations, under a
  // disjoint ``iteration_uid`` range (seeded via
  // ``iteration_offset_hint = global_iter_index``), so per-cut
  // ``extra=0..N-1`` cannot collide across levels.  Each
  // iteration's call stamps a fresh ``iteration_uid``, so two
  // iterations can both use ``extra=0..N-1`` without collision.
  const auto stamp_for_scene =
      [&](SparseRow& row, SceneIndex scene_index, int extra)
  {
    sddp_share_cut_tag.apply_to(row);
    row.context = make_iteration_context(
        sim.uid_of(scene_index), phase_uid, uid_of(iteration_index), extra);
  };

  // **`multicut` broadcast** (PLP-faithful) — scene S's backward cut
  // references S's OWN dedicated column `varphi_S` (set up by the
  // backward-pass retarget in `sddp_method_iteration.cpp`), and EVERY
  // scene-LP carries the full set `varphi_0..N-1` priced at the M4
  // weight `w_r = p_s` (`alpha_col_weights`; = 1/N under uniform
  // probabilities).
  // Broadcasting scene S's cut onto scene D's LP therefore forces
  //   varphi_S_D ≥ Q_S*(x_S_trial)
  // i.e. `varphi_S` in EVERY LP is bounded ONLY by scenario-S's cuts —
  // no cut ever over-tightens another scene's own bound.  Under
  // UNIFORM scene probabilities the resulting recursion is the Bellman
  // recursion of the stagewise-RESAMPLED process (scene data redrawn
  // at every phase boundary), for which the LB is valid (theorem M1);
  // the objective's Σ_s (1/N)·varphi_s is that process's expected
  // cost-to-go — NOT a general `E[Q]` identity, and NOT certified for
  // non-uniform probabilities (theorem M3).  See
  // `docs/formulation/sddp-cut-validity.md` §8.  PLP parity:
  // `plp-agrespd.f:94` IColx = NCol-NSimul+ISimul source indexing,
  // `defprbpd.f:810` 1/N averaging.  `bound_alpha_for_cut` (called per
  // cut below) releases whichever `varphi_s` the cut references.
  //
  // Each cut already carries its source-scene metadata from the
  // caller's row builder, so we stamp here only to overwrite with the
  // DESTINATION scene's context (each scene's LP needs a unique-within-LP
  // label; the source scene's metadata is fine cross-scene but breaks the
  // duplicate-label invariant within one LP when the same cut is appended
  // multiple times for the broadcast).
  std::vector<SparseRow> all_cuts;
  // Source scene of each entry of `all_cuts`: the backward pass already
  // installed the cut on that scene, so the broadcast skips it there
  // unless `share_cut_own_scene` keeps the legacy copy.
  std::vector<SceneIndex> all_sources;
  {
    size_t total = 0;
    for (const auto& cuts : scene_cuts) {
      total += cuts.size();
    }
    all_cuts.reserve(total);
    all_sources.reserve(total);
  }
  for (auto&& [si, cuts] : enumerate<SceneIndex>(scene_cuts)) {
    all_cuts.insert(all_cuts.end(), cuts.begin(), cuts.end());
    all_sources.insert(all_sources.end(), cuts.size(), si);
  }
  const bool own_scene_copy = planning.options().sddp_share_cut_own_scene();
  // Cut coefficient filter (`cut_coeff_filter.hpp`), against the
  // destination LP's column box — same as every other install path.
  const double ceps = planning.options().sddp_cut_coeff_eps();

  if (all_cuts.empty()) {
    return;
  }

  if (mode == CutSharingMode::one_phi || mode == CutSharingMode::exchangeable) {
    // PLP (`FSeparaCortes`, plp-agrespd.f): under one phi the cuts of a
    // snowmelt stage stay in their own simulation.  The flag read is the one
    // of the stage whose LP receives the cut, as in the multicut pricing.
    // `exchangeable` groups are proven per scene, so they need no rule.
    if (mode == CutSharingMode::one_phi
        && planning.options().sddp_dependent_hydrology_mode()
            == DependentHydrologyMode::persistent
        && phase_has_dependent_hydrology(sim.phases()[phase_index]))
    {
      return;
    }
    // `exchangeable`: copies stay inside a group of scenes proven to
    // share the same future (`scene_groups`, from the start-up check).
    const auto same_group = [&](SceneIndex a, SceneIndex b)
    {
      return scene_groups.empty()
          || scene_groups[to_size(a)] == scene_groups[to_size(b)];
    };
    // PLP "one phi": ONE α per scene-LP.  Scene s's cut bounds scene s's
    // own folded future, V_s = p_s · V̄; the destination's is p_d · V̄, so
    // the row is rescaled by p_d / p_s on everything but α.  The source
    // scene's own cut is already on its LP (the backward pass installed
    // it), so it is not broadcast back.  Validity needs V̄ common to the
    // scenes — checked once at start-up (`check_scene_exchangeability`).
    const auto masses = scene_probability_masses(sim);
    for (const auto dst : iota_range<SceneIndex>(0, num_scenes)) {
      const double p_dst = masses[to_size(dst)];
      std::vector<SparseRow> stamped_cuts;
      int extra = 0;
      for (auto&& [src, cuts] : enumerate<SceneIndex>(scene_cuts)) {
        const double p_src = masses[to_size(src)];
        if (src == dst || cuts.empty() || p_src <= 0.0 || !same_group(src, dst))
        {
          continue;
        }
        const auto* alpha = find_alpha_state_var(sim, src, phase_index);
        if (alpha == nullptr) {
          continue;
        }
        const auto alpha_col = alpha->col();
        const double ratio = p_dst / p_src;
        for (const auto& src_cut : cuts) {
          auto cut = src_cut;
          cut.lowb *= ratio;
          for (auto&& [col, coeff] : cut.cmap) {
            if (col != alpha_col) {
              coeff *= ratio;
            }
          }
          stamp_for_scene(cut, dst, extra++);
          stamped_cuts.push_back(std::move(cut));
        }
      }
      if (stamped_cuts.empty()) {
        continue;
      }
      auto& li = planning.system(dst, phase_index).linear_interface();
      // Filtered AFTER the p_d / p_s rescale: the rescale can push a
      // term below the threshold.
      for (auto& cut : stamped_cuts) {
        std::ignore = li.filter_cut_row(cut, ceps);
      }
      li.add_rows(stamped_cuts, /*eps=*/0.0);
      for (const auto& cut : stamped_cuts) {
        li.record_cut_row(cut);
      }
      bound_alpha_for_cuts(planning, dst, phase_index, stamped_cuts);
    }
    return;
  }

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    // Bulk-install path — the broadcast lands ALL `all_cuts.size()`
    // cuts onto every scene's LP, so the inner loop below is a
    // genuine within-cell bulk opportunity (multiple cuts landing on
    // ONE LinearInterface).  Replaces the per-cut `add_cut_row` loop
    // with: stamp + α-release pass, single `add_rows` dispatch, then
    // per-cut `record_cut_row` for low-memory replay.  Saves
    // N-1 backend round-trips per destination scene.
    //
    // `bound_alpha_for_cut` is idempotent across the batch (it's just
    // a `set_col_low_raw / set_col_upp_raw` to ±DblMax on the same α
    // column, mirrored into `m_dynamic_cols_`).  The early-out on
    // `cut.cmap.contains(α_col)` short-circuits cuts that don't
    // reference α — same gating as the per-cut path.
    //
    // ``extra`` is the per-cut counter within this destination
    // scene's broadcast — unique within (scene, phase, iter) so
    // the metadata invariant holds even when N source cuts land
    // on the same LP.  `iota_range` keeps the index strongly
    // typed (no raw int loop counter).
    std::vector<SparseRow> stamped_cuts;
    stamped_cuts.reserve(all_cuts.size());
    for (auto&& [extra, src_cut] : enumerate<int>(all_cuts)) {
      if (!own_scene_copy
          && all_sources[static_cast<std::size_t>(extra)] == scene_index)
      {
        continue;  // already on its own scene (backward pass)
      }
      auto cut = src_cut;  // copy: per-scene/per-cut stamp below
      stamp_for_scene(cut, scene_index, extra);
      stamped_cuts.push_back(std::move(cut));
    }

    // Step 1: bulk row dispatch — single backend call.
    auto& li = planning.system(scene_index, phase_index).linear_interface();
    for (auto& cut : stamped_cuts) {
      std::ignore = li.filter_cut_row(cut, ceps);
    }
    if (stamped_cuts.empty()) {
      continue;
    }
    li.add_rows(stamped_cuts, /*eps=*/0.0);

    // Step 2: per-cut bookkeeping (`active_cuts()` + low-memory replay).
    for (const auto& cut : stamped_cuts) {
      li.record_cut_row(cut);
    }

    // Step 3: release α (only fires for cuts that reference α; the
    // call is idempotent across cuts, so a redundant release is a
    // cheap no-op).  Backward-pass optimality cuts that demand α > 0
    // require this release; a raw `add_row + record_cut_row` pair
    // would skip it and leave α frozen at `lowb = uppb = 0`, observed
    // on a large hydrothermal case as silent infeasibility.  It runs
    // AFTER the rows are recorded because the α floor is derived from
    // `active_cuts()` (see `add_cut_row`).
    // One re-floor for the whole broadcast (`bound_alpha_for_cuts`): the
    // per-cut loop recomputed the same floor `stamped_cuts.size()` times.
    bound_alpha_for_cuts(planning, scene_index, phase_index, stamped_cuts);
  }

  SPDLOG_TRACE("SDDP sharing: added {} cuts to phase {} for all {} scenes",
               all_cuts.size(),
               phase_index,
               num_scenes);
}

}  // namespace gtopt
