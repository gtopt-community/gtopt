/**
 * @file      sddp_enums.hpp
 * @brief     Named enum types for SDDP and boundary-cut options
 * @date      2026-03-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines all enum types used by SddpOptions and MonolithicOptions
 * (boundary cuts).  Extracted from sddp_options.hpp so that the
 * struct definition stays focused on the option fields.
 */

#pragma once

#include <array>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

// ─── BoundaryCutsMode ───────────────────────────────────────────────────────

/**
 * @brief How boundary (future-cost) cuts are loaded for the last phase.
 *
 * - `noload`:    Do not load boundary cuts even if a file is given.
 * - `separated`: Load cuts per scene (scene UID matching; default).
 * - `combined`:  Broadcast all cuts into all scenes.
 * - `phi_expectation`: PLP-literal terminal FCF.  The CSV's `scene`
 *   column is read as a PLANE-HYDROLOGY index j (PLP `ISimul`, NOT a
 *   gtopt scene UID).  Every scene's terminal LP carries
 *   NVarPhi = |distinct j| φ_j columns, each priced `p_s / NVarPhi`
 *   (the folded form of PLP's `1/NVarPhi` — `defprbpd.f:812-818`),
 *   each bounded below by hydrology-j's cuts at FULL magnitude (the
 *   CSV must be RAW — no `1/NVarPhi` pre-division).  Terminal FCF
 *   `= (1/NVarPhi) Σ_j max_cuts_j(V_end) = E_j[FCF_j(V_end)]`, an
 *   expectation over the plane hydrologies, independent of the run's
 *   scene count.  The forward UB carries this term at the realized
 *   terminal volumes (PLP `ZSPFAdd` semantics) — see
 *   `docs/formulation/sddp-cut-validity.md` §9.
 */
enum class BoundaryCutsMode : uint8_t
{
  noload = 0,  ///< Skip loading boundary cuts
  separated = 1,  ///< Per-scene cut assignment (default)
  combined = 2,  ///< Broadcast all cuts to all scenes
  phi_expectation = 3,  ///< PLP-literal: NVarPhi φ_j columns per LP,
                        ///< priced p_s/NVarPhi, raw per-hydrology cuts
};

inline constexpr auto boundary_cuts_mode_entries =
    std::to_array<EnumEntry<BoundaryCutsMode>>({
        {.name = "noload", .value = BoundaryCutsMode::noload},
        {.name = "separated", .value = BoundaryCutsMode::separated},
        {.name = "combined", .value = BoundaryCutsMode::combined},
        {.name = "phi_expectation", .value = BoundaryCutsMode::phi_expectation},
    });

[[nodiscard]] constexpr auto enum_entries(BoundaryCutsMode /*tag*/) noexcept
{
  return std::span {boundary_cuts_mode_entries};
}

// ─── BoundaryCutSharingMode ─────────────────────────────────────────────────

/**
 * @brief How terminal/boundary (future-cost) cuts are shared across scenes.
 *
 * The terminal-phase analogue of `CutSharingMode` (which governs the
 * intermediate phases).  `boundary_cuts_mode` controls *whether* / from where
 * boundary cuts are loaded; this controls *how the loaded cuts are scoped to
 * scenes* on the terminal α.
 *
 * - `per_scene` (default): each scene's terminal α is bounded ONLY by its own
 *   scenario's boundary cuts (scene-UID matched).  Valid; the terminal-phase
 *   analogue of `cut_sharing_mode = none`.  Pairs with `none` / `multicut`.
 * - `shared`: broadcast every boundary cut onto every scene's single terminal
 *   α.  Valid only when the post-horizon value function is scenario-identical;
 *   otherwise over-tightens the terminal α (same LB > UB failure mode as the
 *   intermediate broadcast modes).
 * - `multicut`: N terminal α columns (one per source scene), scenario-s cut →
 *   terminal `varphi_s`, priced at the M4 weight w_r = p_s (= 1/N under
 *   uniform probabilities).  Full PLP fidelity; pairs with
 *   `cut_sharing_mode = multicut`.
 *
 * Back-compat: the legacy `boundary_cuts_mode` scope values map here —
 * `separated` → `per_scene`, `combined` → `shared`.
 */
enum class BoundaryCutSharingMode : uint8_t
{
  per_scene = 0,  ///< Each scene's terminal α bounded only by its own cuts
  shared = 1,  ///< Broadcast each boundary cut onto every scene's terminal α
  multicut = 2,  ///< N terminal α columns, cut s → varphi_s, priced at the
                 ///< M4 weight w_r = p_s (= 1/N under uniform probabilities)
};

inline constexpr auto boundary_cut_sharing_mode_entries =
    std::to_array<EnumEntry<BoundaryCutSharingMode>>({
        {.name = "per_scene", .value = BoundaryCutSharingMode::per_scene},
        {.name = "shared", .value = BoundaryCutSharingMode::shared},
        {.name = "multicut", .value = BoundaryCutSharingMode::multicut},
        // Back-compat aliases for the legacy boundary_cuts_mode scope
        // spellings.
        {.name = "separated",
         .value = BoundaryCutSharingMode::per_scene,
         .is_alias = true},
        {.name = "combined",
         .value = BoundaryCutSharingMode::shared,
         .is_alias = true},
    });

[[nodiscard]] constexpr auto enum_entries(
    BoundaryCutSharingMode /*tag*/) noexcept
{
  return std::span {boundary_cut_sharing_mode_entries};
}

// ─── CutSharingMode ────────────────────────────────────────────────────────

/**
 * @brief SDDP cut sharing mode across scenes in the backward pass.
 *
 * When `multicut` is selected, the backward pass is synchronized
 * per-phase: all scenes complete a phase before cuts are broadcast and
 * the next phase is processed.
 *
 * - `none` (default): each scene's single α is bounded only by that
 *   scene's own cuts.  Every scene optimises against its OWN
 *   persistent-sample-path cost-to-go, so the LB is the wait-and-see
 *   bound `Σ_s p_s·C_s^opt` — **unconditionally valid** (theorem N1 in
 *   `docs/formulation/sddp-cut-validity.md` §7).
 *
 * - `multicut` (PLP-faithful): each scene-LP carries N α columns
 *   (`varphi_0..N-1`, one per source scene), each bounded ONLY by its
 *   own scenario's cuts and priced at the M4 weight `w_r = p_s` (the
 *   owning scene's normalized probability, uniform across the N
 *   columns — `alpha_unit_cost`; = 1/N under uniform probabilities); a
 *   scene-S cut targets `varphi_S` in every destination LP.  The
 *   resulting recursion is the Bellman recursion of the
 *   **stagewise-resampled process** with measure `q_r = p_r` (scene
 *   data redrawn at every phase boundary), so the LB is a valid lower
 *   bound *for that process* for any probability vector (theorems
 *   M1/M4; the pre-M4 uniform 1/N pricing was unsound for non-uniform
 *   probabilities — theorem M3, fixed 2026-07-08).  Note the
 *   objective's future term is the expected cost-to-go of the
 *   resampled process — NOT a general `E[Q]` identity for the
 *   persistent process.  Mirrors PLP `plp-agrespd.f::AgrResPD`
 *   (`IColx = NCol-NSimul+ISimul`).  Full statements and proofs:
 *   `docs/formulation/sddp-cut-validity.md` §8.
 *
 * - `markov` (opt-in, experimental): Markov-chain SDDP — each scene-LP
 *   carries M future-cost columns `varphi_0..M-1` (one per Markov
 *   state), scene-S's backward cut lands on `varphi_{m(S)}` in every
 *   scene-LP, and `varphi_{m'}` is priced
 *   `w_{s,m'} = p_s·P[m(s)][m'] / pi_{m'}` (theorem MK1).  Requires
 *   `markov_states` (scene→state assignment) and `markov_transition`
 *   (row-stochastic M×M matrix) in `sddp_options`.  Generalizes
 *   `multicut`: M = N singleton states with transition rows equal to
 *   the normalized scene probabilities reproduce the multicut layout.
 *   Full derivation and validity conditions:
 *   `docs/formulation/sddp-markov.md`.
 *
 * @note REMOVED 2026-07-08: the legacy `accumulate`, `broadcast_mean`
 * (alias `expected`), and `max` modes were deleted — all three
 * broadcast onto the destination scene's own α and are KNOWN INVALID
 * for distinct sample paths (LB > UB compounding across iterations;
 * verdicts in `docs/formulation/sddp-cut-validity.md` §7, history in
 * `docs/analysis/investigations/sddp/sddp_cut_sharing_fix_plan_2026-04-30.md`
 * and git).  Their names now fail parsing with a hard error pointing
 * at `none` / `multicut`.
 */
enum class CutSharingMode : uint8_t
{
  none = 0,  ///< No sharing; each scene's single α is bounded only by its own
             ///< cuts (per-scene persistent-path bound; unconditionally
             ///< valid LB — theorem N1)
  multicut = 1,  ///< PLP-faithful: N α columns per scene-LP (one per source
                 ///< scene), each bounded ONLY by its own scenario's cuts,
                 ///< priced w_r = p_s (M4; = 1/N under uniform
                 ///< probabilities) → valid LB for the stagewise-RESAMPLED
                 ///< process with measure q_r = p_r for any probability
                 ///< vector (theorems M1/M4)
  markov = 2,  ///< Markov-chain SDDP (opt-in, experimental): M α columns per
               ///< scene-LP (one per Markov state), cut s → varphi_{m(s)},
               ///< priced p_s·P[m(s)][m']/pi_{m'} → valid LB for the
               ///< Markov-modulated resampled process (theorem MK1 in
               ///< docs/formulation/sddp-markov.md; singleton states exact,
               ///< multi-scene states valid-but-loose under A2)
};

inline constexpr auto cut_sharing_mode_entries =
    std::to_array<EnumEntry<CutSharingMode>>({
        {.name = "none", .value = CutSharingMode::none},
        {.name = "multicut", .value = CutSharingMode::multicut},
        {.name = "markov", .value = CutSharingMode::markov},
    });

[[nodiscard]] constexpr auto enum_entries(CutSharingMode /*tag*/) noexcept
{
  return std::span {cut_sharing_mode_entries};
}

/// True when @p name spells one of the cut-sharing modes REMOVED on
/// 2026-07-08 (`accumulate`, `broadcast_mean` / `expected`, `max`) —
/// KNOWN INVALID cross-scene broadcasts; see
/// `docs/formulation/sddp-cut-validity.md` §7.  Ingestion paths use
/// this to fail loudly with a removal message instead of the generic
/// unknown-name error (and instead of silently degrading to a default).
[[nodiscard]] constexpr auto is_removed_cut_sharing_mode_name(
    std::string_view name) noexcept -> bool
{
  for (const auto* removed :
       {"accumulate", "broadcast_mean", "expected", "max"})
  {
    if (detail::ascii_iequals(name, removed)) {
      return true;
    }
  }
  return false;
}

/// Error text for a removed cut-sharing mode name — shared by the JSON
/// ingestion path (`json_sddp_options.hpp`) and
/// `parse_cut_sharing_mode` so every entry point reports the same
/// diagnosis.
[[nodiscard]] inline auto removed_cut_sharing_mode_message(
    std::string_view name) -> std::string
{
  return std::format(
      "cut_sharing_mode '{}' was REMOVED 2026-07-08: the accumulate / "
      "broadcast_mean (expected) / max broadcasts are mathematically "
      "invalid for distinct sample paths (see "
      "docs/formulation/sddp-cut-validity.md §7).  Use 'none' "
      "(per-scene, always valid) or 'multicut' (resampled-process LB, "
      "M4 pricing).",
      name);
}

// ─── IntegerCutsMode ───────────────────────────────────────────────────────

/**
 * @brief How the SDDP backward pass builds optimality cuts on cells
 *        whose LP carries integer columns (integer expansion modules,
 *        unit-commitment binaries, …).
 *
 * - `none` (default): legacy behaviour, byte-identical — the backward
 *   pass reads whatever the target solve produced.  On pure-LP cells
 *   this is the certified Theorem-O1 cut; on integer-bearing cells it
 *   is UNSOUND (a MIP re-solve has no reduced costs; the emitted cut
 *   degenerates to a flat `α ≥ z_MIP(v̂)` that can overshoot — see
 *   `docs/analysis/investigations/sddp/sddip_integer_expansion_2026-07.md`
 *   §1).  Kept as the default so pure-LP runs pay nothing and existing
 *   behaviour is unchanged.
 *
 * - `strengthened`: strengthened Benders cuts (Zou, Ahmed & Sun 2019
 *   §5).  On integer-bearing cells the backward step clones the
 *   target LP, relaxes integrality, solves the LP relaxation at the
 *   pinned trial state (duals λ = pinned reduced costs — the sound
 *   LP-relaxation cut), then re-instates integrality, relaxes the
 *   state pins to their physical box, charges `−λ` on the state
 *   columns, and solves ONE MIP: its optimum is the Lagrangian value
 *   L(λ) − ⟨λ, v̂⟩, which replaces the cut intercept.  Valid by weak
 *   Lagrangian duality (Theorem SB1 in the investigation doc) and
 *   never looser than the LP cut (Corollary SB2).  Falls back
 *   silently to the LP-relaxation cut when the MIP solve fails or
 *   times out.  Pure-LP cells never enter this path.
 */
enum class IntegerCutsMode : uint8_t
{
  none = 0,  ///< Legacy behaviour (LP cells certified; MIP cells unsound)
  strengthened = 1,  ///< LP-relaxation cut + Lagrangian (MIP) intercept
};

inline constexpr auto integer_cuts_mode_entries =
    std::to_array<EnumEntry<IntegerCutsMode>>({
        {.name = "none", .value = IntegerCutsMode::none},
        {.name = "strengthened", .value = IntegerCutsMode::strengthened},
    });

[[nodiscard]] constexpr auto enum_entries(IntegerCutsMode /*tag*/) noexcept
{
  return std::span {integer_cuts_mode_entries};
}

// ─── ForwardSamplingMode ───────────────────────────────────────────────────

/**
 * @brief How the SDDP forward pass samples the stochastic scene data.
 *
 * - `persistent` (default): every scene-driver simulates its OWN
 *   scenario data at every phase — the historical behaviour.  The
 *   forward UB is then the Monte-Carlo estimate of the PERSISTENT
 *   per-scene process (each scene rides one frozen sample path end to
 *   end).  Fully gated: this mode never enters the resampling code and
 *   is byte-identical to pre-option builds.
 *
 * - `resampled`: at every phase boundary (`phase > 0`) the driver
 *   re-draws a scene realization with probability `p_r` (normalized
 *   scene `probability_factor`s) and overwrites the phase LP's
 *   stochastic bounds with the drawn scene's data via the bound-only
 *   `update_aperture` machinery (flow discharges + profile bounds —
 *   the same per-element path the aperture backward pass uses; writes
 *   are replay-recorded so low-memory reconstructs preserve them).
 *   The forward UB then estimates the **stagewise-resampled** process
 *   with measure `q_r = p_r` — the SAME process the
 *   `cut_sharing = multicut` lower bound certifies (theorems M1/M4,
 *   `docs/formulation/sddp-cut-validity.md` §8), removing the
 *   Corollary-M2 UB/LB process mismatch by construction.
 *
 * v1 semantics (`resampled`): ONE sampled path per scene-driver per
 * iteration; the draw is a pure deterministic function of
 * `(iteration, scene, phase)` (`sample_forward_realization` — stable
 * under forward-pass backtracking and thread scheduling); the drawn id
 * is cached on `PhaseStateInfo::sampled_scene` so the backward pass
 * re-solves the SAME realization; the simulation pass restores each
 * scene's own persistent data so final outputs keep per-scene
 * semantics.  On heterogeneous dynamics the pure-Benders backward's
 * cuts are built at the sampled realization (WARN-tier vs the
 * persistent tails — theorem doc §8 remark); the certified
 * heterogeneous route remains the aperture backward pass.
 */
enum class ForwardSamplingMode : uint8_t
{
  persistent = 0,  ///< Each scene-driver on its own path (default; legacy).
  resampled = 1,  ///< Probability-weighted re-draw at every phase boundary
                  ///< (deterministic seed; matches the multicut LB process).
};

inline constexpr auto forward_sampling_mode_entries =
    std::to_array<EnumEntry<ForwardSamplingMode>>({
        {.name = "persistent", .value = ForwardSamplingMode::persistent},
        {.name = "resampled", .value = ForwardSamplingMode::resampled},
    });

[[nodiscard]] constexpr auto enum_entries(ForwardSamplingMode /*tag*/) noexcept
{
  return std::span {forward_sampling_mode_entries};
}

// ─── CutDrainMode ──────────────────────────────────────────────────────────

/**
 * @brief How the SDDP async path drains in-flight cuts after the
 * aggregate-convergence signal fires.
 *
 * When `m_stop_requested_` flips in `SDDPMethod::solve_async` (because the
 * aggregate tracker certified an iter as converged), some scenes can still
 * have an in-flight forward+backward pass for the NEXT iter — under
 * `max_async_spread > 0`, a fast scene may be up to `max_async_spread`
 * iters ahead of the slowest one.  Cuts added by those still-running
 * tasks AFTER the stop signal are non-deterministic (their inclusion
 * depends on pool drain timing); we must drop them so the cut count
 * handed off to the next cascade level is reproducible.
 *
 * Three drain strategies are available:
 *
 *  - `count` — snapshot each scene's cut count at the boundary
 *    (per-scene, recorded the moment `m_stop_requested_` flips).
 *    Any cuts pushed past that snapshot get truncated.  Cuts already in
 *    the store at the boundary (including a fast scene's iter-(N+1)
 *    head-start cuts) are kept.  Asymmetric across scenes: faster
 *    scenes carry more cuts into the next level.
 *
 *  - `iteration` — drop every cut whose `iteration_index` is greater
 *    than the last aggregate-certified iter (i.e.
 *    `results.back().iteration_index`).  Symmetric: every scene retains
 *    cuts up to the SAME iter; faster scenes lose their head-start cuts.
 *    Bit-for-bit reproducible irrespective of pool timing.  Recommended
 *    default.
 *
 *  - `all` — no truncation at all; every cut currently in the store
 *    (including any race cuts that landed after the stop signal) is
 *    kept.  Maximises learned-cut retention at the cost of run-to-run
 *    determinism — the inherited cut count for the next cascade level
 *    will vary depending on how many in-flight tasks happened to
 *    finish before the orchestration loop exited.
 *
 * Default `iteration` (introduced 2026-05).  Switch to `count` to
 * preserve the legacy asymmetric behaviour, or to `all` if convergence
 * at the next cascade level is more important than reproducibility.
 */
enum class CutDrainMode : uint8_t
{
  count = 0,  ///< Snapshot per-scene cut count at the stop boundary.
              ///< Legacy behaviour; asymmetric across scenes.
  iteration = 1,  ///< Filter by `cut.iteration_index <= last_certified_iter`.
                  ///< Default; symmetric and run-to-run deterministic.
  all = 2,  ///< Keep every cut currently in the store — no truncation.
            ///< Trades determinism for maximum cut retention.
};

inline constexpr auto cut_drain_mode_entries =
    std::to_array<EnumEntry<CutDrainMode>>({
        {.name = "count", .value = CutDrainMode::count},
        {.name = "iteration", .value = CutDrainMode::iteration},
        {.name = "all", .value = CutDrainMode::all},
    });

[[nodiscard]] constexpr auto enum_entries(CutDrainMode /*tag*/) noexcept
{
  return std::span {cut_drain_mode_entries};
}

// ─── ElasticFilterMode ──────────────────────────────────────────────────────

/**
 * @brief How the elastic filter handles feasibility issues in the backward
 * pass.
 *
 * - `single_cut`: Build a single Benders feasibility cut.
 * - `multi_cut`: Build a Benders cut + per-slack bound cuts.
 * - `chinneck` (default): Run a Chinneck-style elastic IIS filter —
 *   identify the irreducible infeasible subset of fixed state-variable
 *   bounds, then emit per-IIS-bound multi-cuts plus a tightened
 *   Benders cut whose reduced costs come from the IIS-restricted
 *   clone.  More LP solves per fcut event than `multi_cut`, but the
 *   cuts forbid only the true infeasibility-causing region (Chinneck,
 *   *Feasibility and Infeasibility in Optimization*, 2008, §3.5; PLP
 *   `osi_lp_get_feasible_cut`).  Falls back to the full elastic
 *   result when the IIS re-fix step cannot confirm a smaller subset,
 *   so behaviour is no worse than `multi_cut` in the worst case.
 * - `state_repair` (alias `plp`): exact reproduction of PLP's
 *   feasibility-cut formulation (`plp-agrespd.f::AgrElastici` +
 *   `osicallsc.cpp::osi_lp_get_feasible_cut`, default
 *   `FOneFeasRay=FALSE`).  Elastic Phase-1 clone with **unit** slack
 *   costs tilted by 0.01× the previous-basis reduced cost of each
 *   state column; one single-variable cut
 *   `ray_i · x_i ≥ ray_i · nx_i · (1 + fact_eps)` per link with
 *   |ray_i| above the PLP emission tolerance.  NO box clamp, NO
 *   saturation / degenerate-family drops, NO aggregated fallback —
 *   the RHS is bound-consistent by construction because the elastic
 *   slack caps equal the previous phase's state box.  Cuts persist
 *   across iterations (exempt from `forward_infeas_rollback`).
 *   Tolerances: `sddp_options.fact_eps` (PLP FactEPS); cycle cap:
 *   `sddp_options.fact_max_cycles` (PLP FactMXC).  See
 *   `build_plp_feasibility_cuts`.
 * - `farkas_recursive`: the published SDDP-correct RECURSIVE
 *   feasibility cut (Füllner & Rebennack, SIAM Review 2023,
 *   §17.2–17.3).  Elastic Phase-1 clone with flat **unit** slack
 *   costs (the review's eᵀy⁺ + eᵀy⁻, no rc tilt) that ADDITIONALLY
 *   relaxes every feasibility-cut row already installed in the
 *   stage LP with a `+ z_r` slack (the §17.2 `+ I z` term) — so the
 *   clone always solves even when a previously-installed cut is
 *   itself unsatisfiable at the trial (the "relaxed clone
 *   infeasible" kill chain).  Emits ONE aggregated cut per event on
 *   the previous phase, `Σ σ_i·x_i ≥ Σ σ_i·v̂_i + V`, whose
 *   intercept folds the downstream cut intercepts ω_rᵀb_r through
 *   the clone optimum V (strong duality — eq. (17.3)).  Built from
 *   ordinary optimal duals only, never a solver Farkas/ray API
 *   (solver-independence directive).  Shares `fact_eps` /
 *   `fact_max_cycles` and the rollback exemption with
 *   `state_repair`.  See `build_farkas_recursive_cut`.
 */
// NOTE: `backpropagate` (numeric value 2) was a historical fourth
// mode for PLP-style source-bound updates; it was deleted from the
// production code in the forward-pass-installs-fcuts refactor and
// the enum value removed when the parser stopped recognising it.
// Legacy JSON/CLI strings of "backpropagate" now fall through to
// the default (chinneck) via parse_elastic_filter_mode's value_or.
enum class ElasticFilterMode : uint8_t
{
  single_cut = 0,  ///< Build a single Benders feasibility cut
  multi_cut = 1,  ///< Build a Benders cut + per-slack bound cuts
  chinneck = 3,  ///< Build cuts only on the Chinneck IIS (default)
  state_repair = 4,  ///< PLP-exact single-variable cuts (AgrElastici
                     ///< parity; canonical name for the legacy "plp")
  farkas_recursive = 5,  ///< Füllner–Rebennack §17.2–17.3 recursive
                         ///< aggregated cut (installed fcut rows
                         ///< elasticized with +z; ω·b folded via V)
};

/// Includes "cut" as a backward-compatible alias for "single_cut",
/// "iis" as an alias for "chinneck", and "plp" as the legacy alias
/// for "state_repair" (the canonical entry is listed FIRST so
/// `enum_name` / JSON serialization emit "state_repair").
inline constexpr auto elastic_filter_mode_entries =
    std::to_array<EnumEntry<ElasticFilterMode>>({
        {.name = "single_cut", .value = ElasticFilterMode::single_cut},
        {
            .name = "cut",
            .value = ElasticFilterMode::single_cut,
            .is_alias = true,
        },
        {.name = "multi_cut", .value = ElasticFilterMode::multi_cut},
        {.name = "chinneck", .value = ElasticFilterMode::chinneck},
        {.name = "iis", .value = ElasticFilterMode::chinneck, .is_alias = true},
        {.name = "state_repair", .value = ElasticFilterMode::state_repair},
        {
            .name = "plp",
            .value = ElasticFilterMode::state_repair,
            .is_alias = true,
        },
        {
            .name = "farkas_recursive",
            .value = ElasticFilterMode::farkas_recursive,
        },
    });

[[nodiscard]] constexpr auto enum_entries(ElasticFilterMode /*tag*/) noexcept
{
  return std::span {elastic_filter_mode_entries};
}

// ─── ApertureSelectionMode ─────────────────────────────────────────────────

/**
 * @brief How `SddpOptions::num_apertures` selects a subset from each
 * phase's `Phase::apertures` list.
 *
 * `Phase::apertures` is emitted by `plp2gtopt` sorted **wettest →
 * driest**, so the choice of selection rule controls which N entries
 * survive truncation:
 *
 * - `head` (default): pick the **first N** entries — i.e. the N
 *   wettest apertures per phase.  Concentrates effort on the
 *   high-water tail of the distribution.  Best for cascade L0 where
 *   the uninodal relaxation needs only the worst-case wet tail.
 *
 * - `stride`: pick N entries **evenly spaced** across the full
 *   ordered list (indices `i × total / N` for `i = 0..N-1`).  Samples
 *   the whole wetness spectrum — first index is still the wettest,
 *   last index is near the driest.  Best when the level wants a
 *   representative cross-section rather than the tail.
 *
 * When `num_apertures` is `nullopt`, the full per-phase list is used
 * regardless of mode.  When `num_apertures >= len(Phase::apertures)`,
 * the full list survives in either mode.
 */
enum class ApertureSelectionMode : uint8_t
{
  head = 0,  ///< Pick first N (wettest-N when list is wettest-first).
  stride = 1,  ///< Pick N entries evenly spaced across the full list.
  tail = 2,  ///< Pick last N (driest-N when list is wettest-first).
};

inline constexpr auto aperture_selection_mode_entries =
    std::to_array<EnumEntry<ApertureSelectionMode>>({
        {.name = "head", .value = ApertureSelectionMode::head},
        {
            .name = "first",
            .value = ApertureSelectionMode::head,
            .is_alias = true,
        },
        {.name = "stride", .value = ApertureSelectionMode::stride},
        {
            .name = "interleave",
            .value = ApertureSelectionMode::stride,
            .is_alias = true,
        },
        {
            .name = "spread",
            .value = ApertureSelectionMode::stride,
            .is_alias = true,
        },
        {.name = "tail", .value = ApertureSelectionMode::tail},
        {
            .name = "last",
            .value = ApertureSelectionMode::tail,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(
    ApertureSelectionMode /*tag*/) noexcept
{
  return std::span {aperture_selection_mode_entries};
}

// ─── ApertureSolveMode ─────────────────────────────────────────────────────

/**
 * @brief How each backward-pass aperture subproblem is solved and how its
 *        optimality cut's coefficients are recovered.
 *
 * Apertures differ only in column (flow) bounds — or, under
 * `Flow.inflow_model` / profile elements, in equality-row RHS — so the
 * modes trade off per-solve cost against the quality / determinism of
 * the reduced costs that become the cut coefficients:
 *
 * - `cold`: each aperture is an independent **cold barrier solve with
 *   crossover**.  Crossover lands a vertex basis, so the reduced costs
 *   feeding the cut are the exact vertex duals.  Byte-for-byte the legacy
 *   behaviour.
 *
 * - `warm` (**effective default** — an unset option resolves to `warm` in
 *   `PlanningOptionsLP::sddp_aperture_solve_mode()`, and plp2gtopt emits it
 *   explicitly): engages whenever a task holds more than one aperture
 *   (`aperture_chunk_mode = per_scene`, the default, or `chunked` with
 *   K > 1).  The first
 *   aperture in a chunk seeds a basis (cold barrier + crossover, or a dual
 *   seed from the forward basis under `basis_cross_mode = full_cross`);
 *   every subsequent aperture re-optimizes that resident basis with a
 *   **warm dual simplex** solve (a few pivots off the previous optimum,
 *   presolve off) instead of a fresh barrier.  See
 *   `docs/analysis/sddp-aperture-warmstart-fullnetwork.md`.
 *
 * - `reduced_cost`: each aperture is a **cold barrier solve
 *   WITHOUT crossover**.  No vertex basis is formed; the cut coefficients
 *   are taken directly from the interior-point (analytic-center) reduced
 *   costs, whose tolerance-level noise is filtered by `cut_coeff_eps`.
 *   ~35% faster per aperture than `cold` on big cut-laden LPs by skipping
 *   the crossover, at the price of approximate (to barrier tolerance)
 *   duals — see the cut-validity caveat in
 *   `docs/analysis/sddp-aperture-warmstart-fullnetwork.md`.
 *
 * - `dual_shared` (opt-in, Infanger–Morton dual sharing): only the
 *   phase's highest-weight ("representative") aperture is solved; every
 *   other aperture's cut is *synthesized* from the representative's
 *   vertex duals.  Apertures differ only in flow column bounds, so all
 *   aperture LPs share one dual feasible set; weak duality gives the
 *   valid per-aperture bound
 *   `Q_a(x) ≥ L_a + Σ_i rc_i (x_i − v̂_i)` with
 *   `L_a = z* + Σ_j max(d_j,0)·Δl_j + Σ_j min(d_j,0)·Δu_j` over the
 *   changed flow columns — shared slope, per-aperture intercept
 *   correction (Lemma AP2, `docs/formulation/sddp-cut-validity.md` §6).
 *   Falls back to an exact solve on non-finite / sentinel bound deltas,
 *   on row-touching aperture updates (profile elements), and until a
 *   first feasible representative exists.  Target backend: re-solve-free
 *   duals for PDLP/cuOpt-style backends with no warm-start path
 *   (cut-validity ledger F10).
 *
 * - `screened` (opt-in): `dual_shared` plus an exactness screen — the
 *   `aperture_screen_count` synthesized cuts with the largest
 *   |intercept correction| are re-solved exactly on the resident basis
 *   (their corrections flag where the shared support is loosest).
 */
enum class ApertureSolveMode : uint8_t
{
  cold = 0,  ///< Cold barrier + crossover; cut from vertex reduced costs.
  warm = 1,  ///< Warm dual simplex off the resident chunk basis
             ///< (per_scene / chunked K>1).  EFFECTIVE DEFAULT (unset resolves
             ///< to `warm`; see PlanningOptionsLP::sddp_aperture_solve_mode).
  reduced_cost = 2,  ///< Cold barrier, NO crossover; cut from interior-point
                     ///< reduced costs (filtered by cut_coeff_eps).
  dual_shared = 3,  ///< Solve the representative aperture only; synthesize
                    ///< the rest via Infanger–Morton dual sharing (valid
                    ///< per-aperture intercept correction, Lemma AP2).
  screened = 4,  ///< dual_shared + exact re-solve of the top
                 ///< `aperture_screen_count` cuts by |correction|.
};

/// Includes "warm_start" / "barrier" as back-compatible aliases.
inline constexpr auto aperture_solve_mode_entries =
    std::to_array<EnumEntry<ApertureSolveMode>>({
        {.name = "cold", .value = ApertureSolveMode::cold},
        {.name = "warm", .value = ApertureSolveMode::warm},
        {
            .name = "warm_start",
            .value = ApertureSolveMode::warm,
            .is_alias = true,
        },
        {.name = "reduced_cost", .value = ApertureSolveMode::reduced_cost},
        {
            .name = "barrier",
            .value = ApertureSolveMode::reduced_cost,
            .is_alias = true,
        },
        {.name = "dual_shared", .value = ApertureSolveMode::dual_shared},
        {.name = "screened", .value = ApertureSolveMode::screened},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureSolveMode /*tag*/) noexcept
{
  return std::span {aperture_solve_mode_entries};
}

// ─── ApertureChunkMode ─────────────────────────────────────────────────────

/**
 * @brief How the backward-pass apertures of one (scene, phase) cell are
 *        grouped into work-pool tasks.
 *
 * Each task clones the phase LP **once** and solves its apertures in
 * series on that clone; under `aperture_solve_mode = warm` (the effective
 * default) every aperture after the first in a task re-optimizes the
 * resident basis with a few dual-simplex pivots instead of a cold solve.
 *
 * - `per_scene` (**default**): one task per (scene, phase) holding *all*
 *   of its apertures.  Maximum warm-start reuse and one clone per cell;
 *   backward parallelism is capped at the number of scenes.  Measured on
 *   a 16-scene × 16-aperture hydrothermal case: several times faster
 *   backward than `per_aperture`, identical bounds and peak memory.
 *   Legacy integer spelling: `aperture_chunk_size = -1`
 *   (`0` / unset — the former "auto" — also resolves here now).
 * - `per_aperture`: one task per aperture, each on a fresh clone with a
 *   cold solve.  Maximum fan-out, no warm-start reuse.  Legacy integer
 *   spelling: `aperture_chunk_size = 1` (the pre-2026-11 effective
 *   default).
 * - `chunked`: `aperture_chunk_size = K` apertures per task (K ≥ 1).
 *   When K is unset the work-pool-saturation formula
 *   `compute_auto_aperture_chunk_size` picks it.  Legacy integer
 *   spelling: `aperture_chunk_size = K > 1` without a mode.
 *
 * The cuts are mathematically identical across modes (the grouping only
 * changes scheduling and the simplex path), so bounds agree up to solver
 * tolerances.  Resolution of mode + size (incl. the legacy integer
 * encoding) lives in `resolve_aperture_chunk()` (`sddp_aperture.hpp`).
 */
enum class ApertureChunkMode : uint8_t
{
  per_scene = 0,  ///< All apertures of a (scene, phase) in one serial task.
                  ///< DEFAULT.
  per_aperture = 1,  ///< One task (fresh clone, cold solve) per aperture.
  chunked = 2,  ///< K = aperture_chunk_size apertures per task.
};

inline constexpr auto aperture_chunk_mode_entries =
    std::to_array<EnumEntry<ApertureChunkMode>>({
        {.name = "per_scene", .value = ApertureChunkMode::per_scene},
        {.name = "per_aperture", .value = ApertureChunkMode::per_aperture},
        {.name = "chunked", .value = ApertureChunkMode::chunked},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureChunkMode /*tag*/) noexcept
{
  return std::span {aperture_chunk_mode_entries};
}

// The defaults of the aperture grouping (`[sddp] aperture-chunk-mode`),
// of the screened re-solve count (`aperture-screen-count`) and of
// `aperture-infeasibility` are entries of share/gtopt/gtopt-defaults.conf;
// handles `default_aperture_chunk_mode`, `default_sddp_aperture_screen_count`
// and `default_aperture_infeasibility_mode` live in option_defaults.hpp.

// ─── ApertureInfeasibilityMode ─────────────────────────────────────────────

/**
 * @brief What the backward pass does with an aperture LP that is proven
 *        infeasible at the forward trial state.
 *
 * - `drop` (the 1.2.0 behaviour): the aperture is dropped and
 *   the expected optimality cut is renormalised over the remaining
 *   apertures.  Without relatively complete recourse the policy never
 *   learns about the infeasibility (the same trial point and cut repeat),
 *   and an iteration that dropped apertures is never reported converged.
 * - `feasibility_cut` (**default**): once an aperture has been dropped
 *   `aperture_fcut_after_drops` times (default 2) in a (scene, phase) it
 *   switches to "hard" and, from then on, an elastic (Phase-1) clone of
 *   the infeasible aperture LP is solved and a Benders feasibility cut
 *   `Σ πᵢ xᵢ ≥ Σ πᵢ (v̂ᵢ + Δᵢ)` over every link with a nonzero dual is
 *   built at phase s and installed
 *   on phase s-1.  The cut is staged during the backward pass and
 *   committed at the iteration boundary, so it is active from the NEXT
 *   forward pass on and never changes the cut set of the backward pass
 *   that produced it.  A (scene, phase) cell that emitted a feasibility
 *   cut installs NO optimality cut in that iteration (classical L-shaped
 *   rule: Q(x̂) = +∞, and a cut renormalised over the feasible apertures
 *   is not a valid under-estimator of the full expectation away from
 *   x̂).  Apertures that time out / are abandoned (not proven
 *   infeasible) keep the `drop` handling; so does an infeasible aperture
 *   whose cut cannot be built (elastic clone not optimal, no nonzero
 *   link dual, numerically degenerate row), with one WARNING naming
 *   scene, phase, aperture and reason, counted as an fcut fallback.
 */
enum class ApertureInfeasibilityMode : uint8_t
{
  drop = 0,  ///< Drop and renormalise the expected cut (1.2.0 behaviour).
  feasibility_cut = 1,  ///< Elastic feasibility cut on phase s-1, active
                        ///< from the next forward pass (default).
};

inline constexpr auto aperture_infeasibility_mode_entries =
    std::to_array<EnumEntry<ApertureInfeasibilityMode>>({
        {.name = "drop", .value = ApertureInfeasibilityMode::drop},
        {
            .name = "feasibility_cut",
            .value = ApertureInfeasibilityMode::feasibility_cut,
        },
        {
            .name = "fcut",
            .value = ApertureInfeasibilityMode::feasibility_cut,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(
    ApertureInfeasibilityMode /*tag*/) noexcept
{
  return std::span {aperture_infeasibility_mode_entries};
}

// The default of `aperture_infeasibility` (feasibility_cut now)
// is the `[sddp] aperture-infeasibility` entry of the defaults file
// (`default_aperture_infeasibility_mode`, option_defaults.hpp).

// ─── FeasibilityCutLinks ────────────────────────────────────────────────────

/**
 * @brief Which state links enter the aggregated forward-pass feasibility
 *        cut `Σ πᵢ xᵢ ≥ Σ πᵢ (v̂ᵢ + Δᵢ)` (`build_feasibility_cut_physical`).
 *
 * πᵢ is the (sign-flipped) dual of the fixing row `depᵢ + supᵢ − sdnᵢ =
 * v̂ᵢ` of the elastic Phase-1 clone and Δᵢ = sdnᵢ − supᵢ its slack
 * activation.  By complementary slackness Σ πᵢ Δᵢ is the Phase-1 optimum
 * w(v̂), and −π is a subgradient of the convex Phase-1 value function w at
 * v̂, so  w(x) ≥ w(v̂) − πᵀ(x − v̂).  A state x is feasible only if
 * w(x) = 0, hence the cut over EVERY priced link is valid: the classical
 * L-shaped / Benders feasibility cut (Benders 1962; Van Slyke & Wets
 * 1969; Birge & Louveaux 2011, §5.1).
 *
 * - `all` (**default**): keep every link whose |πᵢ| ≥ `cut_coeff_eps`.
 *   Valid for any number of coupled reservoirs.
 * - `plp`: PLP parity (`osicallsc.cpp`, `osi_lp_get_feasible_cut`): also
 *   drop every link whose |Δᵢ| < (|v̂ᵢ| + 1e-8) · `cut_coeff_eps`.  Exact
 *   with a single reservoir, but with several coupled reservoirs the
 *   dropped πⱼ(xⱼ − v̂ⱼ) term is what lets a larger xⱼ compensate a
 *   smaller xᵢ, so the reduced cut can remove feasible states.  Kept
 *   reachable for PLP-parity comparisons.
 */
enum class FeasibilityCutLinks : uint8_t
{
  all = 0,  ///< Every priced link (valid; default).
  plp = 1,  ///< PLP rule: also drop links whose slack barely moved.
};

inline constexpr auto feasibility_cut_links_entries =
    std::to_array<EnumEntry<FeasibilityCutLinks>>({
        {.name = "all", .value = FeasibilityCutLinks::all},
        {.name = "plp", .value = FeasibilityCutLinks::plp},
    });

[[nodiscard]] constexpr auto enum_entries(FeasibilityCutLinks /*tag*/) noexcept
{
  return std::span {feasibility_cut_links_entries};
}

// The default of `feasibility_cut_links` (all: every priced link, the only
// rule that is valid with several coupled reservoirs) is the
// `[sddp] feasibility-cut-links` entry of the defaults file
// (`default_feasibility_cut_links`, option_defaults.hpp).

// The default of `aperture_fcut_after_drops` (2: an aperture is dropped on
// its first 2 proven infeasibilities in a (scene, phase), the early forward
// trajectories often leave the infeasible region by themselves, and gets
// feasibility cuts from the 3rd on) is the `[sddp]
// aperture-fcut-after-drops` entry of the defaults file
// (`default_aperture_fcut_after_drops`, option_defaults.hpp).

// ─── BasisCrossMode ────────────────────────────────────────────────────────

/**
 * @brief Cross-pass simplex-basis warm-start reuse between the SDDP forward
 *        and backward passes.
 *
 * SDDP solves the same per-(scene, phase) LP family in both the forward pass
 * (trial-state simulation) and the backward pass (dual/aperture cut build).
 * A simplex basis from one pass is a valid *warm start* for the other: bounds
 * and appended cut rows change, but `reconcile_basis` extends the basis and
 * the dual/primal simplex repairs any residual infeasibility.  A warm basis
 * only saves pivots — it can never change the optimum or corrupt a cut (cut
 * coefficients come from the converged solve), so every mode is correctness-
 * neutral.  Reuse silently degrades to a cold solve on backends without basis
 * save/restore (only CPLEX and HiGHS support it) and is gated off where the
 * forward/backward row structure is not tail-append compatible (e.g.
 * `aperture_system_file`).
 *
 * - `off`: no basis reuse.
 * - `warm`: same-direction reuse — each forward solve warm-starts from this
 *   cell's OWN forward basis captured the previous iteration (forward→forward)
 *   and saves its basis for the next one.  No forward<->backward crossing.
 * - `forward_to_backward`: the forward solve's basis seeds the backward
 *   dual/aperture solve of the same (scene, phase).
 * - `backward_to_forward`: the backward basis seeds the next forward solve.
 *   On the aperture path that is the cell's aperture chain's last optimal
 *   basis (it already prices the cuts just added on α); on the
 *   non-aperture path, the post-cut target re-solve basis.
 * - `full_cross` (**effective default** — an unset option resolves to
 *   `full_cross` in `PlanningOptionsLP::sddp_basis_cross_mode()`, and
 *   plp2gtopt emits it explicitly): both cross directions + forward→forward
 *   (the forward seed prefers the backward basis, falling back to its own
 *   previous forward basis when no backward basis was captured).
 */
enum class BasisCrossMode : uint8_t
{
  off = 0,  ///< No cross-pass basis reuse.
  warm = 1,  ///< Reuse only within the same pass (resident basis chain).
  forward_to_backward = 2,  ///< Forward basis seeds the backward solve.
  backward_to_forward = 3,  ///< Backward basis seeds the next forward solve.
  full_cross = 4,  ///< Bidirectional + per-aperture basis caching.
                   ///< EFFECTIVE DEFAULT (unset resolves to `full_cross`; see
                   ///< PlanningOptionsLP::sddp_basis_cross_mode).
};

/// Includes "fwd2bwd" / "bwd2fwd" / "cross" as convenience aliases.
inline constexpr auto basis_cross_mode_entries =
    std::to_array<EnumEntry<BasisCrossMode>>({
        {.name = "off", .value = BasisCrossMode::off},
        {.name = "warm", .value = BasisCrossMode::warm},
        {
            .name = "forward_to_backward",
            .value = BasisCrossMode::forward_to_backward,
        },
        {
            .name = "fwd2bwd",
            .value = BasisCrossMode::forward_to_backward,
            .is_alias = true,
        },
        {
            .name = "backward_to_forward",
            .value = BasisCrossMode::backward_to_forward,
        },
        {
            .name = "bwd2fwd",
            .value = BasisCrossMode::backward_to_forward,
            .is_alias = true,
        },
        {.name = "full_cross", .value = BasisCrossMode::full_cross},
        {
            .name = "cross",
            .value = BasisCrossMode::full_cross,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(BasisCrossMode /*tag*/) noexcept
{
  return std::span {basis_cross_mode_entries};
}

// ─── HotStartMode ──────────────────────────────────────────────────────────

/**
 * @brief How the SDDP solver handles hot-start and the output cut file.
 *
 * Controls both whether to load cuts from a previous run and how to
 * handle the combined output file (`sddp_cuts.csv`) at the end of
 * the solve.
 */
enum class HotStartMode : uint8_t
{
  none = 0,  ///< Cold start — no cuts loaded (default)
  keep = 1,  ///< Hot-start; keep original output file unchanged
  append = 2,  ///< Hot-start; append new cuts to original file
  replace = 3,  ///< Hot-start; replace original file with all cuts
};

inline constexpr auto hot_start_mode_entries =
    std::to_array<EnumEntry<HotStartMode>>({
        {.name = "none", .value = HotStartMode::none},
        {.name = "keep", .value = HotStartMode::keep},
        {.name = "append", .value = HotStartMode::append},
        {.name = "replace", .value = HotStartMode::replace},
    });

[[nodiscard]] constexpr auto enum_entries(HotStartMode /*tag*/) noexcept
{
  return std::span {hot_start_mode_entries};
}

// ─── RecoveryMode ───────────────────────────────────────────────────────────

/**
 * @brief Controls what is recovered from a previous SDDP run.
 *
 * - `none`:  No recovery — cold start.
 * - `cuts`:  Recover only Benders cuts from previous run.
 * - `full`:  Recover Benders cuts AND state variable solutions (default).
 */
enum class RecoveryMode : uint8_t
{
  none = 0,  ///< No recovery — cold start
  cuts = 1,  ///< Recover only Benders cuts
  full = 2,  ///< Recover cuts + state variable solutions (default)
};

inline constexpr auto recovery_mode_entries =
    std::to_array<EnumEntry<RecoveryMode>>({
        {.name = "none", .value = RecoveryMode::none},
        {.name = "cuts", .value = RecoveryMode::cuts},
        {.name = "full", .value = RecoveryMode::full},
    });

[[nodiscard]] constexpr auto enum_entries(RecoveryMode /*tag*/) noexcept
{
  return std::span {recovery_mode_entries};
}

// ─── CutMissingKeyMode ─────────────────────────────────────────────────────

/**
 * @brief What a cascade level does with an inherited cut whose state
 *        key `(class, var, uid)` does not resolve in its own LP
 *        (`CascadeTransition::inherit_cuts_missing_key`).
 *
 * - `skip_cut`: drop the whole cut when any coefficient does not
 *               resolve (cascade default).  Fewer cuts is always a
 *               relaxation, so the inherited cut set stays valid.
 * - `drop`:     drop the unresolved coefficient and keep the cut (the
 *               cascade behaviour before 2026-11, and the default of the
 *               non-cascade `load_cuts` / hot-start path).  The cut is
 *               then evaluated as if that state were zero, which is NOT
 *               a valid relaxation when the cost-to-go decreases in the
 *               state (installed capacity): it over-tightens the bound.
 * - `error`:    fail the level load with an error naming the keys.
 */
enum class CutMissingKeyMode : uint8_t
{
  drop = 0,  ///< Drop the coefficient, keep the cut
  skip_cut = 1,  ///< Drop the whole cut (cascade default)
  error = 2,  ///< Fail the cut load
};

inline constexpr auto cut_missing_key_mode_entries =
    std::to_array<EnumEntry<CutMissingKeyMode>>({
        {.name = "drop", .value = CutMissingKeyMode::drop},
        {.name = "skip_cut", .value = CutMissingKeyMode::skip_cut},
        {.name = "error", .value = CutMissingKeyMode::error},
    });

[[nodiscard]] constexpr auto enum_entries(CutMissingKeyMode /*tag*/) noexcept
{
  return std::span {cut_missing_key_mode_entries};
}

// ─── CutKeyMatchMode ───────────────────────────────────────────────────────

/**
 * @brief How an inherited cut's state key is matched in the target LP
 *        (`CascadeTransition::inherit_cuts_key_match`).
 *
 * - `uid_or_name`: by `(class, var, uid)`, then — when the uid does not
 *                  resolve — by the element name recorded in the cut
 *                  file's fingerprint (default).  A renumbered element
 *                  keeps its cuts.
 * - `uid`:         by `(class, var, uid)` only (the behaviour before
 *                  2026-11).
 */
enum class CutKeyMatchMode : uint8_t
{
  uid = 0,  ///< Match by uid only
  uid_or_name = 1,  ///< Match by uid, then by element name (default)
};

inline constexpr auto cut_key_match_mode_entries =
    std::to_array<EnumEntry<CutKeyMatchMode>>({
        {.name = "uid", .value = CutKeyMatchMode::uid},
        {.name = "uid_or_name", .value = CutKeyMatchMode::uid_or_name},
    });

[[nodiscard]] constexpr auto enum_entries(CutKeyMatchMode /*tag*/) noexcept
{
  return std::span {cut_key_match_mode_entries};
}

// ─── CutKeyMismatchMode ────────────────────────────────────────────────────

/**
 * @brief What a cut load does when a state key's uid resolves but names
 *        a DIFFERENT element than the one the cut was written on (a
 *        reused uid; `CascadeTransition::inherit_cuts_key_mismatch`).
 *
 * - `error`: fail the load, naming the keys (default).
 * - `warn`:  warn and re-resolve the coefficient by the recorded name
 *            (unmapped when no element has that name).
 */
enum class CutKeyMismatchMode : uint8_t
{
  error = 0,  ///< Fail the load (default)
  warn = 1,  ///< Warn and re-resolve by name
};

inline constexpr auto cut_key_mismatch_mode_entries =
    std::to_array<EnumEntry<CutKeyMismatchMode>>({
        {.name = "error", .value = CutKeyMismatchMode::error},
        {.name = "warn", .value = CutKeyMismatchMode::warn},
    });

[[nodiscard]] constexpr auto enum_entries(CutKeyMismatchMode /*tag*/) noexcept
{
  return std::span {cut_key_mismatch_mode_entries};
}

// ─── ModelOptionsInherit ───────────────────────────────────────────────────

/**
 * @brief How a cascade level's `model_options` are resolved
 *        (`CascadeLevel::model_options_inherit`,
 *        `CascadeOptions::model_options_inherit`).
 *
 * - `cumulative`: merged onto the PREVIOUS level's effective options
 *                 (default; historical behaviour).  An override set by
 *                 an earlier level stays in force unless restated.
 * - `base`:       merged onto the cascade base (planning
 *                 `model_options` + `cascade_options.model_options`),
 *                 ignoring every earlier level's overrides.
 */
enum class ModelOptionsInherit : uint8_t
{
  cumulative = 0,  ///< Merge onto the previous level (historical)
  base = 1,  ///< Merge onto the cascade base
};

inline constexpr auto model_options_inherit_entries =
    std::to_array<EnumEntry<ModelOptionsInherit>>({
        {.name = "cumulative", .value = ModelOptionsInherit::cumulative},
        {.name = "base", .value = ModelOptionsInherit::base},
    });

[[nodiscard]] constexpr auto enum_entries(ModelOptionsInherit /*tag*/) noexcept
{
  return std::span {model_options_inherit_entries};
}

// ─── MissingCutVarMode ─────────────────────────────────────────────────────

/**
 * @brief How to handle boundary/named cut rows that reference state variables
 *        not present in the current model.
 *
 * - `skip_coeff`: Drop the missing variable's coefficient from the cut but
 *                 still load the cut (default).
 * - `skip_cut`:   Skip the entire cut if any missing variable has a non-zero
 *                 coefficient.
 */
enum class MissingCutVarMode : uint8_t
{
  skip_coeff = 0,  ///< Drop the coefficient, load the cut
  skip_cut = 1,  ///< Skip the entire cut
};

inline constexpr auto missing_cut_var_mode_entries =
    std::to_array<EnumEntry<MissingCutVarMode>>({
        {.name = "skip_coeff", .value = MissingCutVarMode::skip_coeff},
        {.name = "skip_cut", .value = MissingCutVarMode::skip_cut},
    });

[[nodiscard]] constexpr auto enum_entries(MissingCutVarMode /*tag*/) noexcept
{
  return std::span {missing_cut_var_mode_entries};
}

// ─── ConvergenceMode ───────────────────────────────────────────────────────

/**
 * @brief SDDP convergence criterion selection.
 *
 * All modes respect `min_iterations` and `max_iterations`.
 *
 * - `gap_only`:        Converge only when the deterministic gap closes.
 * - `gap_stationary`:  Also declare convergence when the gap stops
 *                      improving.
 * - `statistical`:     Full PLP-style criterion (default).  Adds a
 *                      confidence-interval test for multi-scene problems.
 */
enum class ConvergenceMode : uint8_t
{
  gap_only = 0,  ///< Deterministic gap test only
  gap_stationary = 1,  ///< Gap + stationary gap detection
  statistical = 2,  ///< Gap + stationary + CI (default, PLP-style)
};

inline constexpr auto convergence_mode_entries =
    std::to_array<EnumEntry<ConvergenceMode>>({
        {.name = "gap_only", .value = ConvergenceMode::gap_only},
        {.name = "gap_stationary", .value = ConvergenceMode::gap_stationary},
        {.name = "statistical", .value = ConvergenceMode::statistical},
    });

[[nodiscard]] constexpr auto enum_entries(ConvergenceMode /*tag*/) noexcept
{
  return std::span {convergence_mode_entries};
}

// ─── StationaryBound ───────────────────────────────────────────────────────

/**
 * @brief Which SDDP bound signal the stationary (bound-stall) stop watches.
 *
 * `ub` / `lb`: a bound has stalled when its relative change over the last
 * `stationary_window` iterations is below `stationary_tol`:
 * `|B[i] − B[i−w]| / max(|B[i−w]|, 1e-10) < stationary_tol`.
 * `ub_best`: the best (minimum) UB seen so far, `best_ub[i] = min_{k<=i}
 * UB[k]`, has not improved by more than `stationary_tol` over the window:
 * `(best_ub[i−w] − best_ub[i]) / max(|best_ub[i−w]|, 1e-10) <
 * stationary_tol`.
 * Every mode is still gated by `stationary_gap_ceiling`,
 * `stationary_gap_floor`, the own-iteration window and `min_iterations`.
 *
 * - `ub_best`: the best UB stopped improving (default).  We minimise, so
 *             the UB (cost of a feasible policy) is what matters; robust
 *             to a noisy UB that oscillates without improving, where
 *             `|ΔUB|` never falls under the tolerance.  Ignores the LB and
 *             the sign of the gap (the LB can be untrustworthy with
 *             foreign / hot-start cuts, LB > UB).
 * - `either`: stop when the UB OR the LB has stalled.
 * - `ub`:     `|ΔUB|` stall only (the behaviour before 2026-12).
 * - `lb`:     LB stall only.
 * - `both`:   both bounds must have stalled.
 * - `off`:    no stationary stop; the primary gap test
 *             (`convergence_tol`) is the stop criterion, like
 *             `stationary_tol = 0`.
 *
 * Also used as the "which bound stalled" tag of an iteration result,
 * where `off` means "none".
 */
enum class StationaryBound : uint8_t
{
  either = 0,  ///< UB or LB stalled
  ub = 1,  ///< |ΔUB| stalled (pre-2026-12 rule)
  lb = 2,  ///< LB stalled
  both = 3,  ///< UB and LB stalled
  off = 4,  ///< No stationary stop (gap test only)
  ub_best = 5,  ///< Best (minimum) UB not improving (default)
};

inline constexpr auto stationary_bound_entries =
    std::to_array<EnumEntry<StationaryBound>>({
        {.name = "ub_best", .value = StationaryBound::ub_best},
        {.name = "either", .value = StationaryBound::either},
        {.name = "ub", .value = StationaryBound::ub},
        {.name = "lb", .value = StationaryBound::lb},
        {.name = "both", .value = StationaryBound::both},
        {.name = "off", .value = StationaryBound::off},
    });

[[nodiscard]] constexpr auto enum_entries(StationaryBound /*tag*/) noexcept
{
  return std::span {stationary_bound_entries};
}

// ─── StateVariableLookupMode ───────────────────────────────────────────────

/**
 * @brief How update_lp elements obtain reservoir/battery volume between phases.
 *
 * - `warm_start` (default): volume comes from the previous iteration's
 *   warm-start solution, a recovered state file, or the element's vini.
 * - `cross_phase`: volume is taken from the previous phase's efin within
 *   the same forward pass.
 */
enum class StateVariableLookupMode : uint8_t
{
  warm_start =
      0,  ///< Warm solution / recovery / vini (default, no cross-phase)
  cross_phase = 1,  ///< Previous phase's efin within the same forward pass
};

inline constexpr auto state_variable_lookup_mode_entries =
    std::to_array<EnumEntry<StateVariableLookupMode>>({
        {.name = "warm_start", .value = StateVariableLookupMode::warm_start},
        {.name = "cross_phase", .value = StateVariableLookupMode::cross_phase},
    });

[[nodiscard]] constexpr auto enum_entries(
    StateVariableLookupMode /*tag*/) noexcept
{
  return std::span {state_variable_lookup_mode_entries};
}

// ─── LowMemoryMode ──────────────────────────────────────────────────────

/**
 * @brief Low-memory mode for SDDP solver.
 *
 * Controls whether and how the solver releases backend memory between solves.
 *
 * - `off`:      Disabled — keep solver backend loaded (default).
 * - `compress`: Release solver backend after each solve; keep a (optionally
 *               compressed) FlatLinearProblem snapshot + dynamic columns +
 *               accumulated cuts.  Reconstructed on demand.  Set
 *               `memory_codec = uncompressed` to retain the flat LP raw
 *               (previously the dedicated `snapshot` mode).
 *
 * The previous `rebuild` mode (re-flatten from collections on every solve,
 * no snapshot) was removed 2026-05-13: it delivered no measurable benefit
 * over `compress` on production workloads, while doubling the surface area
 * of LP-lifecycle bugs we had to keep alive.
 */
enum class LowMemoryMode : uint8_t
{
  off = 0,  ///< Disabled — keep solver backend loaded (default)
  compress = 2,  ///< Release solver, keep (optionally compressed) flat LP
};

inline constexpr auto low_memory_mode_entries =
    std::to_array<EnumEntry<LowMemoryMode>>({
        {.name = "off", .value = LowMemoryMode::off},
        {.name = "compress", .value = LowMemoryMode::compress},
        // Readable aliases for `off`: the backend stays resident and the
        // flat LP is kept UNCOMPRESSED — memory is still used, just not
        // compressed.  `normal`/`uncompress` say that better than "off".
        {
            .name = "normal",
            .value = LowMemoryMode::off,
            .is_alias = true,
        },
        {
            .name = "uncompress",
            .value = LowMemoryMode::off,
            .is_alias = true,
        },
        // Back-compat alias: "snapshot" parses to `compress`.  Callers
        // that want the old snapshot semantics (uncompressed flat LP)
        // set `memory_codec = uncompressed` explicitly.
        {
            .name = "snapshot",
            .value = LowMemoryMode::compress,
            .is_alias = true,
        },
        // Back-compat alias: "rebuild" was removed 2026-05-13; route to
        // `compress` so existing configs / CLI invocations don't error.
        // Drop this entry after one release cycle.
        {
            .name = "rebuild",
            .value = LowMemoryMode::compress,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(LowMemoryMode /*tag*/) noexcept
{
  return std::span {low_memory_mode_entries};
}

}  // namespace gtopt
