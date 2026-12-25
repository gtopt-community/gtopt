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
 * - `average`: the average (single) cut of NEWAVE / DECOMP.  The CSV's
 *   `scene` column is a plane index j (N = |distinct j|, as in
 *   `phi_expectation`); for every source `iteration` that holds exactly
 *   one cut of EVERY plane, ONE cut with `rhs = (1/N) Σ_j rhs_j` and
 *   coefficients `(1/N) Σ_j coeff_j` is built (incomplete iterations are
 *   skipped).  The averaged cuts are installed like `combined`: one α per
 *   scene, weighted by the scene probability.  Expectation-preserving
 *   (each averaged cut is a valid lower bound of `(1/N) Σ_j FCF_j`), but
 *   looser than the `phi_expectation` multicut (max of the average ≤
 *   average of the max).
 */
enum class BoundaryCutsMode : uint8_t
{
  noload = 0,  ///< Skip loading boundary cuts
  separated = 1,  ///< Per-scene cut assignment (default)
  combined = 2,  ///< Broadcast all cuts to all scenes
  phi_expectation = 3,  ///< PLP-literal: NVarPhi φ_j columns per LP,
                        ///< priced p_s/NVarPhi, raw per-hydrology cuts
  average = 4,  ///< Per-iteration equal-weight average of the plane cuts,
                ///< installed on the single α like `combined`
};

inline constexpr auto boundary_cuts_mode_entries =
    std::to_array<EnumEntry<BoundaryCutsMode>>({
        {.name = "noload", .value = BoundaryCutsMode::noload},
        {.name = "separated", .value = BoundaryCutsMode::separated},
        {.name = "combined", .value = BoundaryCutsMode::combined},
        {.name = "phi_expectation", .value = BoundaryCutsMode::phi_expectation},
        {.name = "average", .value = BoundaryCutsMode::average},
    });

[[nodiscard]] constexpr auto enum_entries(BoundaryCutsMode /*tag*/) noexcept
{
  return std::span {boundary_cuts_mode_entries};
}

// ─── BoundaryCutFilter ──────────────────────────────────────────────────────

/**
 * @brief Cut-set reduction applied to the boundary cuts before install.
 *
 * - `none` (default): install every cut of the mode's cut set.
 * - `dominated`: drop the cuts that are dominated over the box of the
 *   terminal state columns (another cut, or the max of the others, is
 *   ≥ it everywhere in the box), after merging roundoff duplicates.  The
 *   test runs within each α target group (per plane for
 *   `phi_expectation`, per source scene for multicut sharing, per scene
 *   for `separated`, the whole set for `combined` / `average`), so the
 *   max-envelope each α sees is unchanged on the box.
 */
enum class BoundaryCutFilter : uint8_t
{
  none = 0,  ///< Keep every cut
  dominated = 1,  ///< Drop cuts dominated over the state box
};

inline constexpr auto boundary_cut_filter_entries =
    std::to_array<EnumEntry<BoundaryCutFilter>>({
        {.name = "none", .value = BoundaryCutFilter::none},
        {.name = "dominated", .value = BoundaryCutFilter::dominated},
    });

[[nodiscard]] constexpr auto enum_entries(BoundaryCutFilter /*tag*/) noexcept
{
  return std::span {boundary_cut_filter_entries};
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
  one_phi = 3,  ///< PLP "one phi" (`PLP_ONEPHI_MODE`, plp-agrespd.f): ONE α
                ///< per scene-LP, and every scene's cut is installed on
                ///< every other scene's α, rescaled by p_dest / p_src.
                ///< Valid ONLY when the scenes share the same future
                ///< (identical backward apertures and stage data from the
                ///< next phase on, objectives proportional to p_s); the
                ///< solver checks it at start-up and refuses otherwise.
                ///< Opt-in.
  exchangeable = 4,  ///< Like `one_phi`, but only between scenes PROVEN to
                     ///< share the same future: the start-up check groups
                     ///< the scenes and a cut is copied (rescaled by
                     ///< p_dest / p_src) inside its group only.  Never
                     ///< refuses: scenes with a future of their own keep
                     ///< their own cuts (= `none` for them).  Opt-in.
};

inline constexpr auto cut_sharing_mode_entries =
    std::to_array<EnumEntry<CutSharingMode>>({
        {.name = "none", .value = CutSharingMode::none},
        {.name = "multicut", .value = CutSharingMode::multicut},
        {.name = "markov", .value = CutSharingMode::markov},
        {.name = "one_phi", .value = CutSharingMode::one_phi},
        {.name = "exchangeable", .value = CutSharingMode::exchangeable},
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
 * - `none` (default): the backward pass reads whatever the target
 *   solve produced — on pure-LP cells the certified Theorem-O1 cut.  An
 *   integer-bearing cell would get a flat `α ≥ z_MIP(v̂)` (a MIP re-solve
 *   has no reduced costs) that can overshoot the MIP value function and
 *   lift the LB over the UB (see
 *   `docs/analysis/investigations/sddp/sddip_integer_expansion_2026-07.md`
 *   §1), so such a cell gets the `strengthened` cut below instead, with
 *   one WARNING per run.  Pure-LP runs pay one integrality scan per
 *   cell.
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
  none = 0,  ///< LP cells as solved; integer cells get `strengthened`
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
 * is cached on `PhaseStateInfo::sampled_scene`; the simulation pass
 * restores each scene's own persistent data so final outputs keep
 * per-scene semantics.  The pure-Benders backward pass routes each cut
 * by `resampled_cut_route` (internal #1113): under `multicut` it is
 * built at the drawn realization r and bounds `varphi_r` (rescaled
 * p_r / p_s); under every other mode it is rebuilt from the scene's own
 * data at the forward trial state.  The aperture backward pass builds
 * its expected cut from the aperture data and ignores the draw.
 *
 * - `apertures` (internal #1112): at every phase boundary (`phase > 0`)
 *   the driver draws ONE aperture of the phase's effective aperture list
 *   — the list and weights the aperture backward pass averages over
 *   (`num_apertures`, `aperture_selection_mode`,
 *   `Phase.aperture_probabilities`) — and pins its source scenario's
 *   data onto the phase LP (same `update_aperture` machinery as
 *   `resampled`).  The forward pass then samples the process the
 *   aperture lower bound certifies, so every state a backward aperture
 *   reaches is a forward trial state with positive probability.  With
 *   persistent paths the bound reaches the tree value only if the paths
 *   happen to visit those states; when a forward LP has several optimal
 *   vertices the solver's tie-break decides, and the bound can stall
 *   below the optimum for ever.  Needs the aperture backward pass
 *   (without it the mode behaves as `persistent`, with a warning); an
 *   aperture whose source scenario is not a simulation scenario
 *   (`aperture_directory` data) is never drawn.  The cut does not depend
 *   on the draw (the aperture data overwrite it), so every cut-sharing
 *   mode keeps its meaning.  Same deterministic seed, phase-0 rule,
 *   snowmelt rule and simulation-pass restore as `resampled`.
 */
enum class ForwardSamplingMode : uint8_t
{
  persistent = 0,  ///< Each scene-driver on its own path (default; legacy).
  resampled = 1,  ///< Probability-weighted re-draw at every phase boundary
                  ///< (deterministic seed; matches the multicut LB process).
  apertures = 2,  ///< Draw one aperture of the phase per phase boundary
                  ///< (the aperture-process forward pass, #1112).
};

inline constexpr auto forward_sampling_mode_entries =
    std::to_array<EnumEntry<ForwardSamplingMode>>({
        {.name = "persistent", .value = ForwardSamplingMode::persistent},
        {.name = "resampled", .value = ForwardSamplingMode::resampled},
        {.name = "apertures", .value = ForwardSamplingMode::apertures},
    });

[[nodiscard]] constexpr auto enum_entries(ForwardSamplingMode /*tag*/) noexcept
{
  return std::span {forward_sampling_mode_entries};
}

// ─── AlphaFloorMode ────────────────────────────────────────────────────────

/**
 * @brief How the SDDP α (future-cost) column is floored after a cut
 * (`sddp_options.alpha_floor_mode`).
 *
 * Every optimality cut `α + Σ c_j·x_j ≥ rhs` gives the state-independent
 * floor `rhs − Σ_j max(c_j·x_j)` over the state box (the cut's minimum
 * over `[x_min, x_max]`); `apply_alpha_floor` sets α's lower bound to the
 * minimum of those floors.  A steep first cut (trial state near an empty
 * reservoir) extrapolated to `emax` gives a valid but useless floor far
 * below zero, and the next master can take it (the LB drops to −2.9e9
 * on CEN cases before recovering).
 *
 *  - `auto` (default): when the future cost is PROVABLY ≥ 0 — every
 *    objective term `c_j·x_j` of every later phase is ≥ 0 over the
 *    column box (c_j ≥ 0 with x_j ≥ 0, or c_j ≤ 0 with x_j ≤ 0), no
 *    negative objective constant, no terminal FutureCost / boundary
 *    cuts and no user α — the floor is `max(0, box_min)`.  The proof is
 *    a build-time scan, cached once per SDDP solve.  Otherwise the
 *    floor is the box minimum (one info line says why).
 *  - `box_min`: the cut box minimum only (the behaviour before #947).
 *
 * An explicit `alpha_min` still raises either floor (max of all floors).
 */
enum class AlphaFloorMode : uint8_t
{
  auto_nonneg = 0,  ///< max(0, box minimum) when Q ≥ 0 is proven (default).
  box_min = 1,  ///< Box minimum of the cuts only (legacy).
};

inline constexpr auto alpha_floor_mode_entries =
    std::to_array<EnumEntry<AlphaFloorMode>>({
        {.name = "auto", .value = AlphaFloorMode::auto_nonneg},
        {.name = "box_min", .value = AlphaFloorMode::box_min},
    });

[[nodiscard]] constexpr auto enum_entries(AlphaFloorMode /*tag*/) noexcept
{
  return std::span {alpha_floor_mode_entries};
}

// ─── LowerBoundMode ────────────────────────────────────────────────────────

/**
 * @brief Which SDDP lower bound is reported
 * (`sddp_options.lower_bound_mode`).
 *
 * Every master value is a valid lower bound as long as the cuts and the
 * α floor are valid, so the best one seen so far is too.
 *
 *  - `best` (default): the running maximum of the master values of this
 *    solve.  The reported LB is monotone; the gap and the ΔLB
 *    stationarity signal read it.
 *  - `last`: the master value of the current iteration (before #947).
 *
 * The raw master value is always kept as `lower_bound_raw` (iteration
 * history, `solver_status.json`, iteration log).
 */
enum class LowerBoundMode : uint8_t
{
  best = 0,  ///< Running maximum of the master values (default).
  last = 1,  ///< Current master value (legacy).
};

inline constexpr auto lower_bound_mode_entries =
    std::to_array<EnumEntry<LowerBoundMode>>({
        {.name = "best", .value = LowerBoundMode::best},
        {.name = "last", .value = LowerBoundMode::last},
    });

[[nodiscard]] constexpr auto enum_entries(LowerBoundMode /*tag*/) noexcept
{
  return std::span {lower_bound_mode_entries};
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

// ─── StopSimulationMode ────────────────────────────────────────────────────

/**
 * @brief What a graceful stop (first SIGTERM, sentinel file, API stop)
 * leaves of the simulation pass that follows the training loop.
 *
 *  - `full` — legacy: the simulation pass always runs after a stop and
 *    ignores a graceful stop, so a scene stuck in a long forward
 *    backtrack keeps the process alive until a fast stop.
 *  - `no_backtrack` — default: no simulation pass when the stop arrived
 *    before any training iteration of this solve completed (the policy
 *    is cut-free, as a stop during the setup); otherwise the pass runs,
 *    but a scene that needs a forward backtrack while a stop is pending
 *    is cancelled at that attempt (not written out).  Every first stop
 *    therefore ends within one forward attempt.
 *  - `skip` — no simulation pass after any stop request.
 *
 * Cuts and the status file are saved in every mode.
 */
enum class StopSimulationMode : uint8_t
{
  full = 0,  ///< Legacy: the simulation pass ignores a graceful stop.
  no_backtrack = 1,  ///< Default: no pass after a cut-free stop; no
                     ///< forward backtrack under a pending stop.
  skip = 2,  ///< No simulation pass after a stop.
};

inline constexpr auto stop_simulation_mode_entries =
    std::to_array<EnumEntry<StopSimulationMode>>({
        {.name = "full", .value = StopSimulationMode::full},
        {.name = "no_backtrack", .value = StopSimulationMode::no_backtrack},
        {.name = "skip", .value = StopSimulationMode::skip},
    });

[[nodiscard]] constexpr auto enum_entries(StopSimulationMode /*tag*/) noexcept
{
  return std::span {stop_simulation_mode_entries};
}

// ─── StatelessMode ─────────────────────────────────────────────────────────

/**
 * @brief What SDDP does when the problem has no state variables.
 *
 * Without state links no phase depends on another: the cost-to-go of
 * every phase is a constant, the Benders cuts carry no state
 * coefficient and the optimum is the sum of the phase optima.
 *
 *  - `auto` — default: when no (scene, phase) has a state link and no
 *    cut was loaded (hot start, boundary, inherited cascade cuts), the
 *    training is skipped and every (scene, phase) LP is solved ONCE in
 *    the simulation pass, the phases of a scene in parallel; the run
 *    reports lower bound = upper bound = the sum of the phase costs
 *    (gap 0, converged).  Otherwise the run trains as usual.
 *    The single pass also needs the backward pass to see the forward's
 *    own distribution: no explicit apertures (the synthetic per-scenario
 *    set only), no dependent hydrology, persistent forward sampling, no
 *    `skip_simulation_pass` (a cascade intermediate level trains), and
 *    no resumed iterations.
 *  - `train` — always train; without a state link and a loaded cut an
 *    exact zero gap (LB = UB) stops the training (the cuts are
 *    constants, no later iteration can move the bounds).  `auto` falls
 *    back to this when the single pass does not apply.
 *  - `stationary` — always train and stop only by the configured rules
 *    (no exact-gap stop): the behaviour before `stateless_mode`.
 */
enum class StatelessMode : uint8_t
{
  automatic = 0,  ///< Default: one simulation pass when stateless.
  train = 1,  ///< Iterate; an exact zero gap stops a stateless run.
  stationary = 2,  ///< Iterate; the configured stopping rules only.
};

inline constexpr auto stateless_mode_entries =
    std::to_array<EnumEntry<StatelessMode>>({
        {.name = "auto", .value = StatelessMode::automatic},
        {.name = "train", .value = StatelessMode::train},
        {.name = "stationary", .value = StatelessMode::stationary},
    });

[[nodiscard]] constexpr auto enum_entries(StatelessMode /*tag*/) noexcept
{
  return std::span {stateless_mode_entries};
}

// ─── CutDedupMode ──────────────────────────────────────────────────────────

/**
 * @brief Which backward optimality cuts equal to an installed one are
 *        skipped.
 *
 * A cut equal (type, phase, columns; right-hand side and coefficients
 * within c·eps relative, c = 1e3) to one the scene already installed on
 * that phase is a parallel copy of an existing row: it changes nothing in
 * the LP.  Never applied under cut sharing across scenes (the shared and
 * averaged cuts are built from each iteration's stored cuts).
 *
 *  - `stateless` — default: only in a problem without state variables,
 *    whose cuts are constants rebuilt identically every iteration.
 *  - `all` — every problem (a trial point met again).  The checkpoint of
 *    an iteration whose cuts were all skipped holds none of its cuts, so
 *    a resumed level counts fewer iterations done.
 *  - `off` — install every cut (the behaviour before the option).
 */
enum class CutDedupMode : uint8_t
{
  stateless = 0,  ///< Default: constant cuts of a stateless problem only.
  all = 1,  ///< Every problem.
  off = 2,  ///< Install every cut.
};

inline constexpr auto cut_dedup_mode_entries =
    std::to_array<EnumEntry<CutDedupMode>>({
        {.name = "stateless", .value = CutDedupMode::stateless},
        {.name = "all", .value = CutDedupMode::all},
        {.name = "off", .value = CutDedupMode::off},
    });

[[nodiscard]] constexpr auto enum_entries(CutDedupMode /*tag*/) noexcept
{
  return std::span {cut_dedup_mode_entries};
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
 * - `elastic_recursive`: the published SDDP-correct RECURSIVE
 *   feasibility cut (Füllner & Rebennack, SIAM Review 67(3):415–539, 2025,
 *   doi:10.1137/23M1575093, §17.1).  Elastic Phase-1 clone with flat **unit**
 * slack costs (the review's eᵀy⁺ + eᵀy⁻, no rc tilt) that ADDITIONALLY relaxes
 * every feasibility-cut row already installed in the stage LP with a `+ z_r`
 * slack (the §17.2 `+ I z` term) — so the clone always solves even when a
 * previously-installed cut is itself unsatisfiable at the trial (the "relaxed
 * clone infeasible" kill chain).  Emits ONE aggregated cut per event on the
 * previous phase, `Σ σ_i·x_i ≥ Σ σ_i·v̂_i + V`, whose intercept folds the
 * downstream cut intercepts ω_rᵀb_r through the clone optimum V (strong duality
 * — eq. (17.3)).  Built from ordinary optimal duals only, never a solver
 * infeasibility-ray API (solver-independence directive).  Shares `fact_eps` /
 *   `fact_max_cycles` and the rollback exemption with
 *   `state_repair`.  See `build_elastic_recursive_cut`.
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
  elastic_recursive = 5,  ///< Füllner–Rebennack §17.2–17.3 recursive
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
            .name = "elastic_recursive",
            .value = ElasticFilterMode::elastic_recursive,
        },
        // Deprecated spelling (the cut comes from the elastic filter's
        // optimal duals, not from a Farkas ray): still parsed, with a
        // warning naming the canonical value.
        {
            .name = "farkas_recursive",
            .value = ElasticFilterMode::elastic_recursive,
            .is_alias = true,
            .deprecated_for = "elastic_recursive",
        },
    });

[[nodiscard]] constexpr auto enum_entries(ElasticFilterMode /*tag*/) noexcept
{
  return std::span {elastic_filter_mode_entries};
}

// ─── ApertureSelectionMode ─────────────────────────────────────────────────

/**
 * @brief How `SddpOptions::num_apertures` selects a subset from each
 * phase's wetness-ordered aperture list.
 *
 * The selection walks each phase's apertures in **wettest → driest**
 * order: gtopt's per-phase inflow-energy index over `Phase::apertures`
 * (`aperture_order = "auto"`, the default for every case, see
 * `ApertureOrder`), or the list as written when `aperture_order =
 * "given"` is set by hand.  Of the M ordered
 * apertures:
 *
 * - `head` (default): the **first N** entries — the N wettest
 *   apertures per phase.  Concentrates effort on the high-water tail.
 *
 * - `stride` (aliases `spread`, `interleave`): N entries **spread**
 *   over the order at positions `round(i × (M − 1) / (N − 1))`,
 *   `i = 0..N-1` — the first pick is the wettest, the last the driest,
 *   the interior evenly spaced (rounded half up; positions never
 *   collide for N < M).  N = 1 keeps the middle entry (`M / 2`).
 *   Before 1.5.0 the interior positions were truncated instead of
 *   rounded.
 *
 * When `num_apertures` is `nullopt`, the full per-phase list is used
 * regardless of mode.  When `num_apertures >= len(Phase::apertures)`,
 * the full list survives in either mode.
 */
enum class ApertureSelectionMode : uint8_t
{
  head = 0,  ///< Pick the first N (the N wettest).
  stride = 1,  ///< Spread N over the order, wettest and driest included.
  tail = 2,  ///< Pick last N (driest-N when list is wettest-first).
  /// N ranges around quantile points of the wetness order, cut on the
  /// cumulative inflow energy (water), each with its own probability as
  /// weight (never moved) and represented by its median rank, moved
  /// wetter only as needed so the subset is never drier than the full
  /// list (`select_aperture_strata`, `StrataBasis::water`); `stride` when
  /// the phase has no energies.
  strata = 3,
  /// As `strata`, the quantile points cut on the cumulative probability
  /// (`StrataBasis::probability`).
  strata_probability = 4,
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
        {.name = "strata", .value = ApertureSelectionMode::strata},
        {
            .name = "strata_probability",
            .value = ApertureSelectionMode::strata_probability,
        },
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

// ─── ApertureSolveOrder ────────────────────────────────────────────────────

/**
 * @brief Order in which the backward pass solves the apertures of one
 *        (scene, phase), applied AFTER `num_apertures` picked them.
 *
 * The apertures of a cell are solved as a warm chain on one LP clone
 * (`aperture_chunk_mode`), so the order decides how far each re-solve
 * starts from its optimum.  The expected cut is a probability-weighted
 * sum over the same aperture set, so the order changes neither the set
 * nor the weights — only the pivot path (and, on degenerate LPs, which
 * optimal vertex each aperture ends on).
 *
 * - `given`: the phase's wetness order, wettest → driest — the
 *   `aperture_order` index over `Phase::apertures` (`ApertureOrder`; the
 *   list as written when `aperture_order = "given"` is set by hand).
 * - `reverse` (default): that order backwards (driest → wettest).
 *
 * Both are monotone sweeps of the wetness order: consecutive apertures
 * differ by the smallest inflow step, and each re-solve after a chunk's
 * first is a dual-simplex warm start from the previous basis (only the
 * inflow bounds change, so the basis stays dual feasible).
 * - `uid`: ascending aperture uid — PLP's order (`plpidap2.dat` lists the
 *   apertures of a stage by hydrology index).
 */
enum class ApertureSolveOrder : uint8_t
{
  given = 0,  ///< `Phase::apertures` order.
  reverse = 1,  ///< `Phase::apertures` backwards (default).
  uid = 2,  ///< Ascending aperture uid (PLP's order).
};

inline constexpr auto aperture_solve_order_entries =
    std::to_array<EnumEntry<ApertureSolveOrder>>({
        {.name = "given", .value = ApertureSolveOrder::given},
        {.name = "reverse", .value = ApertureSolveOrder::reverse},
        {.name = "uid", .value = ApertureSolveOrder::uid},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureSolveOrder /*tag*/) noexcept
{
  return std::span {aperture_solve_order_entries};
}

// ─── DependentHydrologyMode ────────────────────────────────────────────────

/**
 * @brief How the backward pass treats stages flagged
 *        `Stage.dependent_hydrology` (PLP `FDesh = T`, snowmelt stages).
 *
 * PLP splits the inflow series of a hydrothermal case in two families.
 * A rain-fed series (`Hid_Indep = T` → `Flow.independent_hydrology`) is
 * re-drawn by every backward aperture of every stage.  A snowmelt series
 * is re-drawn only in stages without the flag; in a dependent stage it
 * keeps the hydrology of the simulation being solved (`plpidape.dat` lists
 * that one hydrology for all apertures, `plp-fasedual.f` picks
 * `ApertInd(IApert, ISimul, IEta)` for it).
 *
 * - `off`: the stage flag is ignored — every Flow follows the aperture in
 *   every stage (the behaviour before the option).
 * - `apertures` (default): in a dependent stage an aperture re-draws only
 *   the flows marked `independent_hydrology`; the others keep the scene's
 *   forward inflow.  A case without flagged stages is unaffected.
 * - `persistent`: `apertures`, plus PLP's future-cost pricing of a
 *   dependent phase (`FijaVar`, `plp-fijasimu.f`): under
 *   `cut_sharing_mode = multicut` the phase LP of scene s prices only its
 *   own column `varphi_s` (weight 1) instead of every `varphi_r` at
 *   `p_s`.  The hydrological year of the scene then persists across the
 *   boundary that leaves a dependent phase (identity transition) and is
 *   re-drawn at the others (uniform transition), as in PLP.  A phase is
 *   dependent when its last stage carries the flag.
 */
enum class DependentHydrologyMode : uint8_t
{
  off = 0,  ///< Ignore `Stage.dependent_hydrology`.
  apertures = 1,  ///< Dependent stages re-draw only the independent flows.
  persistent = 2,  ///< `apertures` + own future-cost column in dependent
                   ///< phases (PLP).
};

inline constexpr auto dependent_hydrology_mode_entries =
    std::to_array<EnumEntry<DependentHydrologyMode>>({
        {.name = "off", .value = DependentHydrologyMode::off},
        {.name = "apertures", .value = DependentHydrologyMode::apertures},
        {.name = "persistent", .value = DependentHydrologyMode::persistent},
    });

[[nodiscard]] constexpr auto enum_entries(
    DependentHydrologyMode /*tag*/) noexcept
{
  return std::span {dependent_hydrology_mode_entries};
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
 *   `aperture_fcut_after_drops` times (default 0: from its first proven
 *   infeasibility) in a (scene, phase) it switches to "hard" and, from
 *   then on, an elastic (Phase-1) clone of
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
 * - `feasibility_cut_reforward` (alias `reforward`; PLP `plp-fasedual.f`
 *   parity): every proven-infeasible aperture gets the same elastic
 *   feasibility cut from its first infeasibility on
 *   (`aperture_fcut_after_drops` is ignored), but the cut is installed
 *   on phase s-1 of the scene AT ONCE.  After all apertures of the cell
 *   were solved, the scene's forward pass is re-run from phase s-1 to
 *   phase s (iterations below `aperture_fcut_reduced_iterations`, PLP
 *   "Fase dual reducida", DualFactIter) or to the last phase (later
 *   iterations; the scene's backward pass then restarts from the last
 *   phase down to s), and the apertures of phase s are re-solved from the
 *   new trial state.  The loop repeats until every aperture is feasible;
 *   the optimality cut of the cell is then built as usual, in the same
 *   iteration.  At most `fact_max_cycles` (PLP FactMXC) aperture solves
 *   per (scene, phase) and iteration may emit cuts; past it, a cut that
 *   cannot be built, or a re-forward that fails, the aperture falls back
 *   to drop-and-renormalise.  With `aperture_fcut_sharing` the cut is
 *   also staged for the other scenes (committed at the iteration
 *   boundary).
 */
enum class ApertureInfeasibilityMode : uint8_t
{
  drop = 0,  ///< Drop and renormalise the expected cut (1.2.0 behaviour).
  feasibility_cut = 1,  ///< Elastic feasibility cut on phase s-1, active
                        ///< from the next forward pass (default).
  /// PLP `fasedual` parity: the feasibility cut is installed on phase s-1
  /// at once, the scene's forward pass is re-run over phases s-1..s
  /// (s-1..T after `aperture_fcut_reduced_iterations` iterations) and the
  /// apertures of phase s are re-solved from the new state before the
  /// optimality cut is built.
  feasibility_cut_reforward = 2,
};

/// True for the modes that build aperture feasibility cuts.
[[nodiscard]] constexpr bool builds_aperture_fcuts(
    ApertureInfeasibilityMode mode) noexcept
{
  return mode != ApertureInfeasibilityMode::drop;
}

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
        {
            .name = "feasibility_cut_reforward",
            .value = ApertureInfeasibilityMode::feasibility_cut_reforward,
        },
        {
            .name = "reforward",
            .value = ApertureInfeasibilityMode::feasibility_cut_reforward,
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

// ─── ApertureDropWeighting ─────────────────────────────────────────────────

/**
 * @brief How the expected optimality cut of a (scene, phase) cell is built
 *        when some of its backward apertures were dropped (infeasible, timed
 *        out, abandoned, or a feasibility cut could not be built).
 *
 * With aperture probabilities pₖ (Σₖ pₖ = 1), feasible set F, dropped set
 * D and per-aperture cuts cₖ(x) ≤ Qₖ(x), the expected cost-to-go is
 * Q(x) = Σₖ pₖ Qₖ(x).  The legacy cut renormalised over F,
 *   α ≥ (1/P_F) Σ_{k∈F} pₖ cₖ(x),   P_F = Σ_{k∈F} pₖ,
 * is a valid under-estimator only if (1 − P_F)·Q_F(x) ≤ Σ_{k∈D} pₖ Qₖ(x),
 * which nothing guarantees: with a hard storage cap and no spillway the
 * WET (cheap) apertures are the infeasible ones, so the cut overestimates
 * Q and inflates the lower bound.
 *
 * - `lower_bound` (**default**): keep the probability mass,
 *   α ≥ Σ_{k∈F} pₖ cₖ(x) + Σ_{k∈D} pₖ L, where L ≤ Qₖ(x) for every k
 *   and x is the declared floor of the cost-to-go (`alpha_min`).  Valid
 *   whenever L is.  Without a finite `alpha_min` no L is known and the
 *   cell falls back to `skip_cut` (logged).
 * - `skip_cut`: no optimality cut for that cell in that iteration
 *   (always valid; the cell learns again in a later iteration).
 * - `renormalise` (alias `renormalize`; the pre-fix behaviour): the cut
 *   above, renormalised over F.  Possibly INVALID; every such cut is
 *   tagged `rcut`, counted, and warned about once per run.
 */
enum class ApertureDropWeighting : uint8_t
{
  lower_bound = 0,  ///< Σ_F pₖcₖ + Σ_D pₖ·alpha_min (default)
  skip_cut = 1,  ///< no optimality cut for the cell this iteration
  renormalise = 2,  ///< legacy renormalisation over F (possibly invalid)
};

inline constexpr auto aperture_drop_weighting_entries =
    std::to_array<EnumEntry<ApertureDropWeighting>>({
        {
            .name = "lower_bound",
            .value = ApertureDropWeighting::lower_bound,
        },
        {.name = "skip_cut", .value = ApertureDropWeighting::skip_cut},
        {
            .name = "renormalise",
            .value = ApertureDropWeighting::renormalise,
        },
        {
            .name = "renormalize",
            .value = ApertureDropWeighting::renormalise,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(
    ApertureDropWeighting /*tag*/) noexcept
{
  return std::span {aperture_drop_weighting_entries};
}

// The default of `aperture_drop_weighting` (lower_bound) is the
// `[sddp] aperture-drop-weighting` entry of the defaults file
// (`default_aperture_drop_weighting`, option_defaults.hpp).

// ─── RollbackScope ─────────────────────────────────────────────────────────

/**
 * @brief Which cuts `forward_infeas_rollback` deletes from a scene whose
 *        forward pass is infeasible
 *        (`sddp_options.forward_infeas_rollback_scope`).
 *
 * - `all` (default): every cut the scene accumulated (the feasibility
 *   cuts exempt under `state_repair` / `elastic_recursive`).
 * - `fcuts_only`: only the feasibility cuts; the optimality cuts stay.
 *   They are built from valid subproblem duals, so they remain valid
 *   lower bounds whatever the forward trajectory did, and the scene's
 *   master does not restart from the α floor.
 */
enum class RollbackScope : uint8_t
{
  all = 0,  ///< Delete every cut of the scene (default).
  fcuts_only = 1,  ///< Delete only the feasibility cuts.
};

inline constexpr auto rollback_scope_entries =
    std::to_array<EnumEntry<RollbackScope>>({
        {.name = "all", .value = RollbackScope::all},
        {.name = "fcuts_only", .value = RollbackScope::fcuts_only},
    });

[[nodiscard]] constexpr auto enum_entries(RollbackScope /*tag*/) noexcept
{
  return std::span {rollback_scope_entries};
}

// ─── ApertureFailureValue ──────────────────────────────────────────────────

/**
 * @brief How an aperture that stays failed (no optimality cut: proven
 *        infeasible past the feasibility-cut path, timed out, abandoned)
 *        enters the expected cut of its (scene, phase) cell
 *        (`sddp_options.aperture_failure_value`).
 *
 * The aperture keeps its probability mass when a per-aperture value
 * cᵏ(x) ≤ Qₖ(x) is available; only the last fallback,
 * `aperture_drop_weighting`, counts it as dropped.
 *
 * - `wettest` (**default**, alias `cheapest`): a PROVEN-infeasible
 *   aperture k TRANSFERS its whole probability p_k onto the per-aperture
 *   cut of the nearest FEASIBLE aperture on the WET side of the ordered
 *   wetness list — the feasible aperture with the greatest rank
 *   strictly smaller than k's in `Phase.apertures` (wettest → driest,
 *   as written, never in the `aperture_solve_order`) — by ADDING p_k to
 *   that cut's weight in the cell's expected cut: no new row, no
 *   renormalisation, the cell keeps its full mass.  Several failed
 *   apertures collapsing on the same target accumulate there.  Under
 *   free disposal of water (cost-to-go non-increasing in the inflow) the
 *   transferred expectation stays ≤ the true cell cost-to-go, since
 *   c_t(x) ≤ Q_t(x) ≤ Q_k(x) for t wetter than k; with spill O&M costs,
 *   capped spillways or spill only at vmax it can exceed it by up to the
 *   disposal cost of the extra water — a modelling proxy, not a proven
 *   bound.  k's feasibility cut is built the same iteration.  Tighter than
 * the 1.4.0 wet fill, which valued every failure with the cut of the WETTEST
 * feasible aperture: the nearest wetter one carries a higher valid cut, so the
 *   cell's lower bound is at least as good.  When no feasible aperture
 *   is wetter than k (k is the cell's wettest, or nothing solved) the
 *   transfer has no target: k falls back to `stale`, then to
 *   `drop_weighting` (logged; an aperture with a feasibility cut keeps
 *   today's handling, its mass at the floor of `aperture_fcut_cell_cut`).
 *   No elastic solve is made.
 * - `drop_weighting` (the behaviour before 1.4): the aperture is
 *   dropped and the cell's cut follows `aperture_drop_weighting`.
 * - `elastic`: every failed aperture left without a feasibility cut
 *   (proven infeasible past the repeat cap or with an unbuildable cut,
 *   in the `aperture_fcut_after_drops` soft window, timed out, abandoned,
 *   non-optimal) is solved elastic (its state links relaxed with
 *   penalised slacks, original objective KEPT) and its value and
 *   fixing-row duals give the cut — valid because the elastic LP is a
 *   relaxation: V_el(x) ≤ Qₖ(x) wherever Qₖ is finite.  Else `stale`,
 *   else `drop_weighting`.  While a feasibility cut is still built the
 *   aperture is NOT valued (no double cut).
 * - `stale`: the last optimality cut of the same (scene, phase,
 *   aperture) — still ≤ Qₖ (later cuts only raise Qₖ).  Else
 *   `drop_weighting`.
 *
 * The legacy renormalisation stays reachable only as
 * `aperture_drop_weighting = renormalise`.
 */
enum class ApertureFailureValue : uint8_t
{
  drop_weighting = 0,  ///< drop; cut per `aperture_drop_weighting`
  elastic = 1,  ///< elastic value cut, then stale, then drop_weighting
  stale = 2,  ///< last per-aperture cut, then drop_weighting
  /// probability transferred onto the next wetter feasible aperture
  /// (default, owner rule 2026-12-12), then stale, then drop_weighting
  wettest = 3,
};

inline constexpr auto aperture_failure_value_entries =
    std::to_array<EnumEntry<ApertureFailureValue>>({
        {
            .name = "drop_weighting",
            .value = ApertureFailureValue::drop_weighting,
        },
        {.name = "elastic", .value = ApertureFailureValue::elastic},
        {.name = "stale", .value = ApertureFailureValue::stale},
        {.name = "wettest", .value = ApertureFailureValue::wettest},
        {
            .name = "cheapest",
            .value = ApertureFailureValue::wettest,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(ApertureFailureValue /*tag*/) noexcept
{
  return std::span {aperture_failure_value_entries};
}

// ─── ApertureFcutCellCut ───────────────────────────────────────────────────

/**
 * @brief Optimality cut of a (scene, phase) cell whose infeasible
 *        apertures produced feasibility cuts
 *        (`sddp_options.aperture_fcut_cell_cut`).
 *
 * - `lower_bound` (**default**): with `aperture_drop_weighting =
 *   lower_bound`, the cell also installs the probability-preserving
 *   optimality cut: the feasible apertures at their ORIGINAL
 *   probabilities and every failed aperture (infeasible with or without
 *   a feasibility cut, timed out, abandoned, non-optimal) at the floor L
 *   of `aperture_drop_weighting`,
 *     α ≥ Σ_F pₖ cₖ(x) + Σ_D pₖ L,
 *   next to the feasibility cuts.  Any other weighting, the PLP
 *   re-forward mode, or no finite L → `skip`.
 * - `skip`: the classical L-shaped rule — such a cell installs only its
 *   feasibility cuts in that iteration (the behaviour before).
 */
enum class ApertureFcutCellCut : uint8_t
{
  lower_bound = 0,  ///< Feasibility cuts + probability-preserving cut.
  skip = 1,  ///< Feasibility cuts only (L-shaped, previous rule).
};

inline constexpr auto aperture_fcut_cell_cut_entries =
    std::to_array<EnumEntry<ApertureFcutCellCut>>({
        {.name = "lower_bound", .value = ApertureFcutCellCut::lower_bound},
        {.name = "skip", .value = ApertureFcutCellCut::skip},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureFcutCellCut /*tag*/) noexcept
{
  return std::span {aperture_fcut_cell_cut_entries};
}

// ─── ApertureFailureDump ───────────────────────────────────────────────────

/**
 * @brief Which failed backward apertures get their LP saved for debugging
 *        (`sddp_options.aperture_failure_dump`).
 *
 * An aperture that solves (optimal, or proven infeasible with a valid
 * feasibility cut) is never a problem; only a failure that leaves the
 * cell WITHOUT a valid cut is worth a dump.  The dump is the clone exactly
 * as solved (aperture bounds / RHS, fixed trial state, installed cuts),
 * written to `<log_directory>/aperture_failures/` with a JSON sidecar.
 *
 * - `none`: never dump.
 * - `no_cut` (**default**): apertures that produced no valid optimality or
 *   feasibility cut — timed out, abandoned, non-optimal (after the
 *   `aperture_rescue` retry, when on) and proven-infeasible apertures whose
 *   feasibility cut could not be built.
 * - `all`: `no_cut` plus proven-infeasible apertures that DID get a
 *   feasibility cut, and proven-infeasible apertures dropped under the
 *   soft `aperture_fcut_after_drops` phase (debug only).
 * - `timed_out`: ONLY apertures whose solve hit `aperture_timeout`,
 *   whether the elastic retry (`aperture_timeout_retry`) then gave them
 *   a cut or not (the outcome is in the sidecar's `elastic_retry`).
 *   Nothing else: no proven-infeasible, abandoned or non-optimal
 *   aperture, and no `aperture_fcut_dump_after` repeat dump, so the
 *   `aperture_failure_dump_max` budget is not used up by apertures a
 *   feasibility cut already fixes.
 *
 * Capped by `aperture_failure_dump_max` dumps per run.
 */
enum class ApertureFailureDump : uint8_t
{
  none = 0,  ///< Never dump.
  no_cut = 1,  ///< Dump apertures that left no valid cut (default).
  all = 2,  ///< Also proven-infeasible apertures (debug).
  timed_out = 3,  ///< Only apertures that hit `aperture_timeout`.
};

inline constexpr auto aperture_failure_dump_entries =
    std::to_array<EnumEntry<ApertureFailureDump>>({
        {.name = "none", .value = ApertureFailureDump::none},
        {.name = "no_cut", .value = ApertureFailureDump::no_cut},
        {.name = "all", .value = ApertureFailureDump::all},
        {.name = "timed_out", .value = ApertureFailureDump::timed_out},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureFailureDump /*tag*/) noexcept
{
  return std::span {aperture_failure_dump_entries};
}

// ─── ApertureRescueMode ────────────────────────────────────────────────────

/**
 * @brief Retry of a backward aperture whose solve ended `abandoned` or
 *        `non_optimal` (`sddp_options.aperture_rescue`).
 *
 * Those are numerical failures, not proofs, so one retry on the same clone
 * may still produce a valid cut.  A time-out is not retried here: it goes
 * to the elastic filter instead (`sddp_options.aperture_timeout_retry`,
 * see `ApertureTimeoutRetry`), or is dropped under `none`.
 *
 * - `none`: the legacy handling — one cold barrier + crossover retry with
 *   presolve on, within `aperture_timeout - elapsed` (at least 1 s).
 * - `numerics` (**default**): one rescue solve with presolve OFF (it
 *   disambiguates infeasible-or-unbounded), the backend's numerical
 *   emphasis on (`SolverOptions::numerical_emphasis`: CPLEX
 *   NUMERICALEMPHASIS + aggressive scaling + Markowitz 0.9; HiGHS
 *   forced scaling; other backends only the algorithm / presolve
 *   change) and the other algorithm family (barrier + crossover after a
 *   simplex solve, dual simplex after a barrier solve), within
 *   `min(aperture_timeout - elapsed, aperture_timeout / 2)`.  Optimal →
 *   the cut is used (counted `rescued`); proven infeasible → the normal
 *   feasibility-cut path; still failing → dropped (and dumped as
 *   `abandoned_after_rescue` / `non_optimal_after_rescue`, or
 *   `timed_out_after_rescue` when the rescue hit its own time limit).
 */
enum class ApertureRescueMode : uint8_t
{
  none = 0,  ///< Legacy cold barrier retry.
  numerics = 1,  ///< Numerics-emphasis rescue solve (default).
};

inline constexpr auto aperture_rescue_mode_entries =
    std::to_array<EnumEntry<ApertureRescueMode>>({
        {.name = "none", .value = ApertureRescueMode::none},
        {.name = "numerics", .value = ApertureRescueMode::numerics},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureRescueMode /*tag*/) noexcept
{
  return std::span {aperture_rescue_mode_entries};
}

// ─── ApertureTimeoutRetry ──────────────────────────────────────────────────

/**
 * @brief What happens to a backward aperture whose solve hit
 *        `aperture_timeout` (`sddp_options.aperture_timeout_retry`).
 *
 * - `none`: the legacy handling — the aperture is dropped as `timed_out`
 *   (valued by the real-cost elastic value cut only when it is
 *   `unrecoverable`, i.e. feasibility cuts are active).
 * - `elastic` (**default**): the aperture goes straight to the elastic
 *   filter.  Its real-cost elastic clone (`elastic_accept_solve`: the
 *   aperture LP with the original objective kept and every fixed state
 *   link relaxed by two slacks priced at the elastic energy value) is
 *   solved cold with barrier + crossover, presolve on, within its own
 *   `aperture_timeout` window.  The outcome always decides the aperture:
 *     - zero slack activation (every slack within `tolerance_factor ×
 *       feasible_eps`): the elastic optimum IS the aperture LP's optimum
 *       (with the slacks at 0 the clone is the original LP and its
 *       objective is the original one), so the optimality cut built from
 *       the clone's value and fixing-row duals is the aperture's value
 *       cut.  Counted `timeout_rescued`.
 *     - positive slack activation: the clone is a relaxation (original
 *       costs + priced slacks), so the same value cut is a valid
 *       under-estimate and is the aperture's cut; an aperture already
 *       on the staged feasibility-cut route (`aperture_infeasibility`,
 *       past `aperture_fcut_after_drops`) takes that route instead.
 *     - the elastic solve itself fails or times out: dropped as today,
 *       failure kind `timed_out_after_elastic` (counted separately).
 *
 * The elastic value is a valid lower bound in every case: the clone is a
 * relaxation of the aperture LP, so V_el(x) <= Q(x) and its cut is a
 * valid support wherever Q is finite.
 */
enum class ApertureTimeoutRetry : uint8_t
{
  none = 0,  ///< Drop a timed-out aperture (legacy).
  elastic = 1,  ///< Solve its elastic clone with barrier (default).
};

inline constexpr auto aperture_timeout_retry_entries =
    std::to_array<EnumEntry<ApertureTimeoutRetry>>({
        {.name = "none", .value = ApertureTimeoutRetry::none},
        {.name = "elastic", .value = ApertureTimeoutRetry::elastic},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureTimeoutRetry /*tag*/) noexcept
{
  return std::span {aperture_timeout_retry_entries};
}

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

// The default of `aperture_fcut_after_drops` (0: the L-shaped rule from an
// aperture's first proven infeasibility; N > 0 drops the first N and builds
// the expected cut with `aperture_drop_weighting`) is the `[sddp]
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
 * - `full_cross` (the default until 2026-12; an unset option now resolves
 *   to `off` in `PlanningOptionsLP::sddp_basis_cross_mode()`): both cross
 *   directions + forward→forward
 *   (the forward seed prefers the backward basis, falling back to its own
 *   previous forward basis when no backward basis was captured).
 */
enum class BasisCrossMode : uint8_t
{
  off = 0,  ///< No cross-pass basis reuse.  DEFAULT (unset resolves to
            ///< `off`; see PlanningOptionsLP::sddp_basis_cross_mode).
  warm = 1,  ///< Reuse only within the same pass (resident basis chain).
  forward_to_backward = 2,  ///< Forward basis seeds the backward solve.
  backward_to_forward = 3,  ///< Backward basis seeds the next forward solve.
  full_cross = 4,  ///< Bidirectional + per-aperture basis caching (the
                   ///< default until 2026-12).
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

// ─── ForwardParamProfile ────────────────────────────────────────────────────

/**
 * @brief Solver parameter profile of a SEEDED SDDP forward solve.
 *
 * Only matters when `basis_cross_mode` installs a seed basis on a forward
 * solve (`warm`, `backward_to_forward`, `full_cross`).  The basis is
 * installed either way.
 *
 * - `main` (internal #973): the forward keeps its own pass options
 *   — method and parameters from the main `param_file` (e.g.
 *   `solvers/cplex.prm`) plus the typed `forward_solver_options`.  No
 *   `advanced_basis` request, so the `<solver>_warmstart` sibling is NOT
 *   read and presolve-off is not forced; CPLEX's
 *   `ADVIND` stays at its default (1), so a simplex method set by the
 *   `.prm` or the typed options starts from the installed basis.  A method
 *   left to the solver with no `param_file` is solved by dual simplex
 *   (CPLEX automatic with threads > 1 is the concurrent optimizer, not
 *   reproducible in the opportunistic parallel mode; see
 *   `seeded_forward_options`).
 * - `warm` (default since 2026-12-18): the warm re-solve profile —
 *   `advanced_basis` + dual simplex + presolve off, then the
 *   `<solver>_warmstart` sibling.  The first forward solve of a cell has
 *   no seed and stays cold (barrier + crossover), every later one is a
 *   dual simplex off the saved basis (`forward_warm_fallback_ratio` guards
 *   cells where that is slower).
 */
enum class ForwardParamProfile : uint8_t
{
  main = 0,  ///< Main param file + typed forward options
  warm = 1,  ///< Warm re-solve profile (advanced_basis, dual, sibling)
             ///< (DEFAULT)
};

inline constexpr auto forward_param_profile_entries =
    std::to_array<EnumEntry<ForwardParamProfile>>({
        {.name = "main", .value = ForwardParamProfile::main},
        {.name = "warm", .value = ForwardParamProfile::warm},
    });

[[nodiscard]] constexpr auto enum_entries(ForwardParamProfile /*tag*/) noexcept
{
  return std::span {forward_param_profile_entries};
}

// ─── BackwardSeedSource ─────────────────────────────────────────────────────

/**
 * @brief Seed basis of the FIRST solve of each backward aperture chain.
 *
 * An aperture chain is the apertures of one (scene, phase) cell solved in
 * series on one LP clone (`aperture_chunk_mode`); after its first solve the
 * chain is warm (dual simplex off the resident basis).  This option picks
 * the basis the first solve starts from:
 *
 * - `auto` (default): the previous iteration's first-aperture basis when
 *   `aperture_seed_basis` is on (and `basis_cross_mode` is not
 *   `forward_to_backward` / `full_cross`), else the cell's forward basis of
 *   this iteration.  Until 2026-12-19 the last case had no seed (the
 *   backward pass method, barrier): the CPLEX default (`basis_cross_mode =
 *   off`) solved every chain start with barrier; `none` keeps that.
 * - `forward`: the cell's forward basis of this iteration, whatever
 *   `basis_cross_mode` is (the forward pass captures it; the forward solve
 *   itself stays as `basis_cross_mode` says).
 * - `previous`: the previous iteration's first-aperture basis of the cell
 *   (captured every iteration).  The first iteration has none: barrier +
 *   primal crossover (the cold anchor).
 * - `none`: no seed; every chain starts with the backward pass method.
 *
 * A seed is a warm start only: it never changes an optimum or a cut.  It
 * is ignored on backends without basis save/restore (cuOpt) and under
 * `aperture_solve_mode = reduced_cost`.  `backward_warm_fallback_ratio`
 * guards cells where the seeded start is slow.
 */
enum class BackwardSeedSource : uint8_t
{
  automatic = 0,  ///< Legacy rule (basis_cross_mode / aperture_seed_basis)
                  ///< (DEFAULT)
  forward = 1,  ///< This iteration's forward basis of the cell
  previous = 2,  ///< Previous iteration's first-aperture basis
  none = 3,  ///< No seed
};

inline constexpr auto backward_seed_source_entries =
    std::to_array<EnumEntry<BackwardSeedSource>>({
        {.name = "auto", .value = BackwardSeedSource::automatic},
        {.name = "forward", .value = BackwardSeedSource::forward},
        {.name = "previous", .value = BackwardSeedSource::previous},
        {.name = "none", .value = BackwardSeedSource::none},
    });

[[nodiscard]] constexpr auto enum_entries(BackwardSeedSource /*tag*/) noexcept
{
  return std::span {backward_seed_source_entries};
}

// ─── SimulationUbCheck ──────────────────────────────────────────────────────

/**
 * @brief Consistency check of the simulation upper bound against the last
 *        training upper bound.
 *
 * After the simulation pass, a relative difference
 * `|ub_sim - ub_train| / max(1, |ub_train|)` above `convergence_tol` means
 * the simulated policy is not the one the training bounds certify.
 *
 * - `warn_and_unconverge` (default): warn and report the run as not
 *   converged (`solver_status.json`: `converged = false`,
 *   `simulation_ub_mismatch = true`).
 * - `warn`: warn only; the convergence status is kept.
 * - `off`: no check (an INFO line as before).
 */
enum class SimulationUbCheck : uint8_t
{
  warn_and_unconverge = 0,  ///< Warn + converged = false (DEFAULT)
  warn = 1,  ///< Warn only
  off = 2,  ///< No check
};

inline constexpr auto simulation_ub_check_entries =
    std::to_array<EnumEntry<SimulationUbCheck>>({
        {.name = "warn_and_unconverge",
         .value = SimulationUbCheck::warn_and_unconverge},
        {.name = "warn", .value = SimulationUbCheck::warn},
        {.name = "off", .value = SimulationUbCheck::off},
    });

[[nodiscard]] constexpr auto enum_entries(SimulationUbCheck /*tag*/) noexcept
{
  return std::span {simulation_ub_check_entries};
}

// ─── ApertureOrderCheck ─────────────────────────────────────────────────────

/**
 * @brief Wetness-order coherence check of `Phase.apertures` for
 *        `aperture_selection_mode` truncation.
 *
 * `num_apertures` sub-selection (`head` / `tail` / `stride`) assumes each
 * phase's aperture list is written wettest → driest (that is the documented
 * contract and what generators like plp2gtopt emit).  When the assumption
 * fails — e.g. an arbitrary-order list — `head` silently solves the DRIEST
 * opening as if it were the wettest, the warmup trains on wrong hydrology
 * and the cascade inherits invalid cuts.
 *
 * At validation time, when sub-selection is active (0 < num_apertures <
 * list length), the check scores each aperture of each phase by its
 * per-phase inflow energy (sum of `Flow.discharge` over the phase's
 * blocks, indexed by the aperture's `source_scenario`) and warns when the
 * picked extreme (`head`: the first entry; `tail`: the last; `stride`
 * with N ≥ 2: both ends) is not the corresponding wetness extreme.
 *
 * - `warn` (default): one warning per offending phase, naming the phase,
 *   the selected aperture and its inflow-energy ratio vs the extreme.
 * - `off`: no check.
 *
 * The check is a safeguard only: it never changes what `head`/`tail`/
 * `stride` select.  Under `aperture_order = "auto"` (default) a phase
 * list gtopt could rank already follows its inflow-energy index, so the
 * per-phase warning is only issued for `"given"` cases (and for phases
 * without their own list); the "could not verify" warning stays.  It only
 * sees inflows given as inline per-scenario `[scenario][stage][block]`
 * arrays; phases whose inflows are file-backed or not resolvable are
 * skipped silently.
 */
enum class ApertureOrderCheck : uint8_t
{
  warn = 0,  ///< Warn per offending phase (DEFAULT)
  off = 1,  ///< No check
};

inline constexpr auto aperture_order_check_entries =
    std::to_array<EnumEntry<ApertureOrderCheck>>({
        {.name = "warn", .value = ApertureOrderCheck::warn},
        {.name = "off", .value = ApertureOrderCheck::off},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureOrderCheck /*tag*/) noexcept
{
  return std::span {aperture_order_check_entries};
}

// ─── ApertureOrder ──────────────────────────────────────────────────────────

/**
 * @brief Whose wetness order the aperture consumers follow
 *        (`sddp_options.aperture_order`).
 *
 * `num_apertures` (`head` / `tail` / `stride` / `aperture_quantile`),
 * `aperture_solve_order` (`given` / `reverse`) and `aperture_failure_value
 * = wettest` read each phase's apertures wettest → driest.
 *
 * - `automatic` (`"auto"`, default): gtopt ranks every phase that has
 *   its own `Phase.apertures` list by the per-phase inflow energy of
 *   each aperture (Σ duration × `Flow.discharge` of its source scenario
 *   over the phase's blocks — the measure of `aperture_order_check`),
 *   wettest first, equal energies by ascending aperture uid.  The
 *   ranking is a per-phase PERMUTATION INDEX over the list
 *   (`PhaseLP::aperture_wet_order`); the list, the aperture definitions
 *   and their data are never reordered or copied.  A phase that cannot
 *   be ranked keeps its list order (identity index).
 * - `given`: the list as written is the wetness order (identity index
 *   everywhere), set by hand to keep a list's order.  No converter
 *   writes it: `automatic` is the default for every case.
 */
enum class ApertureOrder : uint8_t
{
  automatic = 0,  ///< gtopt ranks the apertures by inflow energy (DEFAULT)
  given = 1,  ///< The Phase.apertures order is trusted as written
};

inline constexpr auto aperture_order_entries =
    std::to_array<EnumEntry<ApertureOrder>>({
        {.name = "auto", .value = ApertureOrder::automatic},
        {.name = "given", .value = ApertureOrder::given},
    });

[[nodiscard]] constexpr auto enum_entries(ApertureOrder /*tag*/) noexcept
{
  return std::span {aperture_order_entries};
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

// ─── FcutEdgeDualMode ──────────────────────────────────────────────────────

/**
 * @brief How the elastic clone keeps box-edge degenerate duals out of
 *        the feasibility cuts (`sddp_options.fcut_edge_dual_mode`,
 *).
 *
 * A state whose trial sits exactly on an edge of its source box has a
 * degenerate fixing-row dual: σ_i = a_iᵀλ + μ_i with μ_i the multiplier
 * of the dependent column's box bound, any value in [a_iᵀλ, c_i] is
 * optimal and solvers return the slack price c_i.  The aggregated cut
 * then prices every state parked at emin / emax although moving it
 * repairs nothing.
 *
 * By Theorem 2 of the review (σ' = σ − rc(dep) with the corrected
 * intercept is valid on the phase rows alone, and the dense cut is that
 * clean cut plus box rows), stripping the box reduced cost is exact:
 *
 * - `free_bound` (default): strip it by construction — drop that
 *   (redundant: the outward slack is capped at 0) bound of the
 *   dependent column in the clone, so dual feasibility forces
 *   rc(dep) = 0 and σ_i = a_iᵀλ.  Same primal, same V, no extra solve;
 *   the cut cuts its trial by exactly V.
 * - `rc_strip`: post-process the at-trial duals, σ'_i = σ_i − rc(dep_i),
 *   intercept + μˡ·(v̂ − l) + μᵘ·(u − v̂) (zero at the edge).  No extra
 *   solve; also cleans near-edge states and states the repair pushes to
 *   a bound.
 * - `nudge`: evaluate edge states just inside the box (1e-5 of the box
 *   width); when that free water covers the whole repair, re-solve at
 *   the trial and then with a uniform floored nudge
 *   (`fcut_edge_nudge_shrink`).  Up to three solves; separation
 *   ≥ (1 − 2κ)·V.
 * - `both`: `nudge` + `rc_strip`.
 * - `off`: legacy at-trial clone with trial-capped slacks (degenerate
 *   edge duals).
 *
 * Every mode but `off` also leaves the elastic slacks uncapped (the
 * dependent column's box bounds the state; a trial-dependent cap that
 * binds gives |σ| > c and a cut that may not cut its own trial — review
 * G1).  `fcut_strip_edge_duals = false` forces `off`.  Not applied under
 * `elastic_mode = state_repair` (PLP parity).
 */
enum class FcutEdgeDualMode : uint8_t
{
  off = 0,  ///< Legacy: degenerate edge duals enter the cut
  nudge = 1,  ///< Evaluate edge states just inside the box (default)
  rc_strip = 2,  ///< Post-process: σ − rc(dep), corrected intercept
  free_bound = 3,  ///< Drop the redundant edge bound: rc(dep) = 0
  both = 4,  ///< nudge + rc_strip
};

inline constexpr auto fcut_edge_dual_mode_entries =
    std::to_array<EnumEntry<FcutEdgeDualMode>>({
        {.name = "off", .value = FcutEdgeDualMode::off},
        {.name = "nudge", .value = FcutEdgeDualMode::nudge},
        {.name = "rc_strip", .value = FcutEdgeDualMode::rc_strip},
        {.name = "free_bound", .value = FcutEdgeDualMode::free_bound},
        {.name = "both", .value = FcutEdgeDualMode::both},
    });

[[nodiscard]] constexpr auto enum_entries(FcutEdgeDualMode /*tag*/) noexcept
{
  return std::span {fcut_edge_dual_mode_entries};
}

// ─── ElasticAlgorithm ──────────────────────────────────────────────────────

/**
 * @brief LP algorithm of the forward elastic (Phase-1) clone
 * (`sddp_options.elastic_algorithm`).
 *
 * The clone's fixing-row duals are the feasibility-cut coefficients and
 * its objective V is the cut's violation.  A barrier solve + crossover
 * locates V only to the barrier's convergence tolerance (~1e-8 relative)
 * — the order of a tiny repair such as Colombia s3 p43 (V = 1.2e-8 LP
 * units) — and the crossover vertex on a degenerate dual face is
 * arbitrary.  Simplex gives exact vertex duals at the feasibility
 * tolerance.
 *
 * Barrier also lands on the analytic centre of a degenerate dual face:
 * in the zero-objective Phase-1 clone the bus-balance dual has a whole
 * optimal range, and its centre prices every electrically coupled
 * basin through its turbines — the cut spreads over hydraulically
 * disconnected reservoirs (small case: barrier gives
 * 3-5 reservoirs per cut, dual simplex the deficit basin alone).
 *
 * This is the algorithm of pass 1; `elastic_second_pass` re-solves after
 * a barrier pass 1 (cold dual simplex by default).
 *
 * - `dual` (default): dual simplex, independent of the forward algorithm.
 * - `inherit`: the forward pass's algorithm.
 * - `primal`: primal simplex.
 * - `barrier`: barrier with primal crossover.
 * - `auto`: the solver's default algorithm (crossover kept on).
 */
enum class ElasticAlgorithm : uint8_t
{
  inherit = 0,  ///< Same as the forward pass
  solver_default = 1,  ///< Solver default ("auto")
  primal = 2,  ///< Primal simplex
  dual = 3,  ///< Dual simplex (default)
  barrier = 4,  ///< Barrier + primal crossover
};

inline constexpr auto elastic_algorithm_entries =
    std::to_array<EnumEntry<ElasticAlgorithm>>({
        {.name = "inherit", .value = ElasticAlgorithm::inherit},
        {.name = "auto", .value = ElasticAlgorithm::solver_default},
        {.name = "primal", .value = ElasticAlgorithm::primal},
        {.name = "dual", .value = ElasticAlgorithm::dual},
        {.name = "barrier", .value = ElasticAlgorithm::barrier},
    });

[[nodiscard]] constexpr auto enum_entries(ElasticAlgorithm /*tag*/) noexcept
{
  return std::span {elastic_algorithm_entries};
}

// ─── ElasticSecondPass ─────────────────────────────────────────────────────

/**
 * @brief Second solve of the forward elastic clone
 * (`sddp_options.elastic_second_pass`).
 *
 * Pass 1 runs `elastic_algorithm` (default dual simplex) and gives V and
 * a starting basis.  Pass 2 re-solves the SAME clone; the cut's duals
 * and V are read from pass 2.  After a barrier pass 1 the re-solve is
 * COLD (no advanced basis): a warm start keeps the crossover vertex,
 * which carries barrier's dense central duals.  After a simplex pass 1
 * it is warm (a no-op confirmation).  The consumed-nudge retries also
 * run with the pass-2 algorithm, never a cold barrier.
 *
 * - `dual` (default): dual simplex.
 * - `crossover`: warm primal simplex (a crossover-style cleanup of the
 *   pass-1 vertex).
 * - `none`: single solve (legacy).
 */
enum class ElasticSecondPass : uint8_t
{
  none = 0,  ///< Single solve (legacy)
  crossover = 1,  ///< Warm primal simplex from the pass-1 basis
  dual = 2,  ///< Warm dual simplex from the pass-1 basis (default)
};

inline constexpr auto elastic_second_pass_entries =
    std::to_array<EnumEntry<ElasticSecondPass>>({
        {.name = "none", .value = ElasticSecondPass::none},
        {.name = "crossover", .value = ElasticSecondPass::crossover},
        {.name = "dual", .value = ElasticSecondPass::dual},
    });

[[nodiscard]] constexpr auto enum_entries(ElasticSecondPass /*tag*/) noexcept
{
  return std::span {elastic_second_pass_entries};
}

// ─── ForwardAcceptElastic ──────────────────────────────────────────────────

/**
 * @brief When the forward pass accepts the elastic repair of a phase
 *        instead of declaring the scene infeasible
 * (`sddp_options.forward_accept_elastic`).
 *
 * At a no-progress point (`forward_no_progress_stop`: the new fcut on
 * p-1 repeats a trial already seen or does not cut it off) the phase is
 * re-solved once at the incoming state repaired by an elastic clone that
 * KEEPS the objective.  Incoming states stay in their box; the shortfall
 * no in-box state covers is put on the requirement rows (the phase's
 * installed fcuts, relaxed for the re-solve only).  Both are priced at
 * `demand_fail_cost × energy_equivalent_factor` per physical unit (the
 * value of the energy the repair invents).  The penalty enters the
 * scene's upper bound; the lower bound is unaffected.
 *
 * - `box_clipped` (default): only when this event's fcut was limited to
 *   the box of p-1 (`fcut_box_check = clip`, a `BOX_CLIPPED` record):
 *   no state of p-1's box repairs p, the shortfall is physical.
 * - `always`: at every no-progress point.
 * - `never`: declare the scene infeasible (legacy).
 */
enum class ForwardAcceptElastic : uint8_t
{
  never = 0,  ///< Scene infeasible at a no-progress point (legacy)
  box_clipped = 1,  ///< Accept only after a box-clipped fcut (default)
  always = 2,  ///< Accept at every no-progress point
};

inline constexpr auto forward_accept_elastic_entries =
    std::to_array<EnumEntry<ForwardAcceptElastic>>({
        {.name = "never", .value = ForwardAcceptElastic::never},
        {.name = "box_clipped", .value = ForwardAcceptElastic::box_clipped},
        {.name = "always", .value = ForwardAcceptElastic::always},
    });

[[nodiscard]] constexpr auto enum_entries(ForwardAcceptElastic /*tag*/) noexcept
{
  return std::span {forward_accept_elastic_entries};
}

// ─── FcutBoxMode ───────────────────────────────────────────────────────────

/**
 * @brief What the forward pass does with new feasibility-cut rows that
 *        no state of the previous phase's box can satisfy
 * (`sddp_options.fcut_box_check`).
 *
 * - `clip` (default): limit each row to its box — a `≥` row whose
 *   coordinate-wise box maximum M is below its bound r becomes
 *   `σᵀx ≥ M` (the strongest version satisfiable in the box: every
 *   state with σ_i ≠ 0 at its favourable bound); a set of rows (multi_cut,
 *   or new rows plus the installed fcuts) infeasible over the box gets
 *   each new bound shifted by its minimal violation (a small box LP,
 *   min Σ w_k v_k).  The residual is logged (`BOX_CLIPPED` in
 *   gtopt_fcut.log): it is the physical shortfall the box cannot cover.
 * - `off`: install the rows unchanged (legacy).
 */
enum class FcutBoxMode : uint8_t
{
  off = 0,  ///< Install unchanged (legacy)
  clip = 1,  ///< Limit the rows to the previous phase's box (default)
};

inline constexpr auto fcut_box_mode_entries =
    std::to_array<EnumEntry<FcutBoxMode>>({
        {.name = "off", .value = FcutBoxMode::off},
        {.name = "clip", .value = FcutBoxMode::clip},
    });

[[nodiscard]] constexpr auto enum_entries(FcutBoxMode /*tag*/) noexcept
{
  return std::span {fcut_box_mode_entries};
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

// ─── InheritCutsLbFailedMode ───────────────────────────────────────────────

/**
 * @brief What a cascade level does when its inherited cuts fail the
 *        inherited-bound check (LB above UB after the level's first
 *        iteration; `CascadeTransition::inherit_cuts_lb_failed`).
 *
 * - `warn`:  log a warning and keep the cuts (default).  The level keeps
 *            iterating and stops by its own rule; its gap may be
 *            negative (LB above UB), which is reported, never treated as
 *            an invalid result.
 * - `purge`: remove every cut of the level (the inherited ones and those
 *            its first iteration built on them) and re-solve the level
 *            with its own cuts only.
 *
 * LB above UB never stops a run, never marks its solution invalid and
 * never suppresses its output (owner rule): there is no abort mode.
 */
enum class InheritCutsLbFailedMode : uint8_t
{
  warn = 0,  ///< Log and keep the cuts (default)
  purge = 1,  ///< Drop every cut and re-solve with own cuts only
};

inline constexpr auto inherit_cuts_lb_failed_mode_entries =
    std::to_array<EnumEntry<InheritCutsLbFailedMode>>({
        {.name = "warn", .value = InheritCutsLbFailedMode::warn},
        {.name = "purge", .value = InheritCutsLbFailedMode::purge},
    });

[[nodiscard]] constexpr auto enum_entries(
    InheritCutsLbFailedMode /*tag*/) noexcept
{
  return std::span {inherit_cuts_lb_failed_mode_entries};
}

// ─── DemandLossEstimateMode ────────────────────────────────────────────────

/**
 * @brief Whether a cascade level serves an analytic estimate of the network
 *        losses as demand (`CascadeTransition::demand_loss_estimate`).
 *
 * - `none`:           no estimate (default).
 * - `previous_level`: `R/V²·f²` of the previous level's line flows, one
 *                     factor per (stage, block) added to the
 *                     `Demand.lossfactor` of every demand.
 */
enum class DemandLossEstimateMode : uint8_t
{
  none = 0,  ///< No estimate (default)
  previous_level = 1,  ///< From the previous level's line flows
};

inline constexpr auto demand_loss_estimate_mode_entries =
    std::to_array<EnumEntry<DemandLossEstimateMode>>({
        {.name = "none", .value = DemandLossEstimateMode::none},
        {.name = "previous_level",
         .value = DemandLossEstimateMode::previous_level},
    });

[[nodiscard]] constexpr auto enum_entries(
    DemandLossEstimateMode /*tag*/) noexcept
{
  return std::span {demand_loss_estimate_mode_entries};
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
 * Every mode is gated by the window (`stationary_window_scope`),
 * `min_iterations` and the opt-in `stationary_gap_floor` (off by
 * default); the UB-LB gap is not a criterion.  `ub_lb` (the default)
 * tests the LB against the looser `stationary_lb_tol`.
 *
 * - `ub_lb`:  the CURRENT UB no longer moves (`|ΔUB| < stationary_tol`
 *             over the window: neither improving nor drifting up) AND the
 *             LB is moderately stationary (`ΔLB < max(stationary_tol,
 *             stationary_lb_tol)`).  Default since 2026-12-18 (owner
 *             rule: the UB must stop improving, the LB be moderately
 *             stationary, the goal is to minimise the UB, and the UB
 *             that counts is the LAST iteration's: its policy, cuts and
 *             outputs are the ones saved, so a flat historical best UB
 *             with a current UB drifting away does not stop the run).
 *
 * - `ub_best`: the best UB stopped improving (the default until
 *             2026-12-07).  We minimise, so
 *             the UB (cost of a feasible policy) is what matters; robust
 *             to a noisy UB that oscillates without improving, where
 *             `|ΔUB|` never falls under the tolerance.  Ignores the LB and
 *             the sign of the gap (the LB can be untrustworthy with
 *             foreign / hot-start cuts, LB > UB).
 * - `either`: stop when the UB OR the LB has stalled.
 * - `ub`:     `|ΔUB|` stall only (the behaviour before 2026-12).
 * - `lb`:     LB stall only.
 * - `both`:   both bounds must have stalled (raw `|ΔUB|`, not the best
 *             UB).
 * - `ub_best_lb`: the best UB stopped improving AND the LB has stalled
 *             (alias `ub_best_and_lb`).  Stricter than `ub_best`: keeps
 *             iterating while the LB still rises even though the best UB
 *             is flat, e.g. a CL-BO run where `ub_best` stops at iter 6
 *             but the best UB still improves 2.3 % at iter 9 and the LB
 *             rises until iter 12.  Default 2026-12-07 .. 2026-12-18
 *             (internal #975); superseded by `ub_lb`.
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
  ub_best = 5,  ///< Best (minimum) UB not improving
  ub_best_lb = 6,  ///< Best UB not improving AND LB stalled
  ub_lb = 7,  ///< Current UB stalled AND LB moderately stalled (default)
};

inline constexpr auto stationary_bound_entries =
    std::to_array<EnumEntry<StationaryBound>>({
        {.name = "ub_best", .value = StationaryBound::ub_best},
        {.name = "either", .value = StationaryBound::either},
        {.name = "ub", .value = StationaryBound::ub},
        {.name = "lb", .value = StationaryBound::lb},
        {.name = "both", .value = StationaryBound::both},
        {.name = "off", .value = StationaryBound::off},
        {.name = "ub_best_lb", .value = StationaryBound::ub_best_lb},
        {.name = "ub_lb", .value = StationaryBound::ub_lb},
        {
            .name = "ub_best_and_lb",
            .value = StationaryBound::ub_best_lb,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(StationaryBound /*tag*/) noexcept
{
  return std::span {stationary_bound_entries};
}

// ─── UbBestFilter ──────────────────────────────────────────────────────────

/**
 * @brief Which iterations the best-UB stall signal (`stationary_bound =
 *        ub_best` / `ub_best_lb`) may take its minimum over (#975).
 *
 * - `none`:  every iteration, raw `upper_bound` (the rule before
 *            2026-12-07).  One outlier iteration with a UB far below the
 *            later ones (a lost scene, a wide-open gap) pins the minimum
 *            and the stop then reduces to the gap ceiling.
 * - `clean`: only "clean" iterations, ranked on `effective_upper_bound()`:
 *            finite UB and LB, no scene probability lost, `effective_gap()
 *            <= stationary_ub_best_max_gap`, and a UB not below the
 *            current LB (LB-consistent eviction; skipped when the current
 *            signed gap is at or below `stationary_gap_floor` or when the
 *            current UB is itself below the current LB, i.e. incoherent /
 *            foreign cuts).  A no-op on healthy runs.
 *
 * Default `none` (`k_default_ub_best_filter`).
 */
enum class UbBestFilter : uint8_t
{
  none = 0,  ///< Raw minimum over every iteration (default)
  clean = 1,  ///< Minimum over clean iterations only
};

inline constexpr auto ub_best_filter_entries =
    std::to_array<EnumEntry<UbBestFilter>>({
        {.name = "none", .value = UbBestFilter::none},
        {.name = "clean", .value = UbBestFilter::clean},
    });

[[nodiscard]] constexpr auto enum_entries(UbBestFilter /*tag*/) noexcept
{
  return std::span {ub_best_filter_entries};
}

/// THE default of `stationary_ub_best_filter` (#975).  The owner chose
/// `stationary_bound = ub_best_lb` as the default stop rule and kept this
/// filter opt-in: `none`.  To make `clean` the default, change it here AND
/// in the `stationary-ub-best-filter` line of both `gtopt-defaults.conf`
/// copies (`share/gtopt/`, `scripts/gtopt_shared/data/`).
inline constexpr UbBestFilter k_default_ub_best_filter = UbBestFilter::none;

// ─── StationaryWindowScope ─────────────────────────────────────────────────

/**
 * @brief Which iterations the stationary window of a cascade level counts
 *        (`stationary_window_scope`).
 *
 * The cascade seeds every level after the first with the last
 * `SDDPMethod::STATIONARY_SEED_DEPTH` (UB, LB) pairs of the previous
 * levels (`SDDPMethod::seed_prior_bounds`, oldest first).
 *
 * - `cumulative` (default): the `stationary_window` minimum counts the
 *   seeded previous-level iterations, so a level that inherits a stable
 *   policy can stop before it has done `stationary_window` iterations of
 *   its own (`min_iterations` and the gap ceiling / floor still apply).
 *   The look-back of iteration `i` is entry `i − w` of the sequence
 *   `[seed ⧺ own iterations]`.  ΔUB / ΔLB compare the current bound with
 *   that entry (as in `level`).  The best-UB signal, while `i − w` falls
 *   in the seed, compares the level's own best UB so far with the best
 *   seeded UB up to `i − w`, two-sided:
 *   `|best_own[i] − best_seed[i−w]| / max(|best_seed[i−w]|, 1e-10)`, so a
 *   cheaper previous model (a relaxed level) does not pin the minimum
 *   and look stalled; once the level has `w` iterations of its own the
 *   best-UB signal is the usual one-sided own-iteration one.
 * - `level`: only the level's own iterations with cuts count (the rule
 *   before 2026-12-07); the seed feeds ΔUB / ΔLB only.
 *
 * Plain (non-cascade) SDDP has no seed: both scopes are identical.
 */
enum class StationaryWindowScope : uint8_t
{
  level = 0,  ///< Own iterations only (pre-2026-12-07)
  cumulative = 1,  ///< Seeded previous-level iterations count (default)
};

inline constexpr auto stationary_window_scope_entries =
    std::to_array<EnumEntry<StationaryWindowScope>>({
        {.name = "cumulative", .value = StationaryWindowScope::cumulative},
        {.name = "level", .value = StationaryWindowScope::level},
    });

[[nodiscard]] constexpr auto enum_entries(
    StationaryWindowScope /*tag*/) noexcept
{
  return std::span {stationary_window_scope_entries};
}

// ─── CutSharingSync ────────────────────────────────────────────────────────

/**
 * @brief When a scene's LP receives the cuts of the other scenes
 *        (`cut_sharing_mode = one_phi | exchangeable`).
 *
 * - `barrier` (default): the backward pass is synchronised per phase —
 *   every scene finishes phase t+1, the new cuts are copied to all
 *   scenes, then phase t starts.  Each scene's cut is built from the
 *   other scenes' cuts of the same iteration, at the price of a wait at
 *   every phase.
 * - `lagged`: every scene runs its backward pass on its own, with no
 *   per-phase wait (as under `cut_sharing_mode = none`); the cuts of the
 *   iteration are copied to the other scenes when the pass ends, before
 *   the next forward pass.  A scene sees the other scenes' cuts one
 *   iteration late.  Reproducible whatever the thread timing.  The cuts
 *   stay valid: a scene's LP holds a subset of valid cuts.
 *
 * Ignored by `multicut` / `markov` (always `barrier`).
 */
enum class CutSharingSync : uint8_t
{
  barrier = 0,  ///< Per-phase synchronised backward pass (default)
  lagged = 1,  ///< Share at the end of the backward pass
};

inline constexpr auto cut_sharing_sync_entries =
    std::to_array<EnumEntry<CutSharingSync>>({
        {.name = "barrier", .value = CutSharingSync::barrier},
        {.name = "lagged", .value = CutSharingSync::lagged},
    });

[[nodiscard]] constexpr auto enum_entries(CutSharingSync /*tag*/) noexcept
{
  return std::span {cut_sharing_sync_entries};
}

// ─── SharedRootPhase ───────────────────────────────────────────────────────

/**
 * @brief Whether the training forward pass solves the first phase once for
 *        all scenes (`sddp_options.shared_root_phase`).
 *
 * - `off` (default): every scene solves its own first phase (phase 0).
 * - `auto`: at start-up the first-phase LPs of the scenes are compared
 *   (bounds, right-hand sides, coefficients and costs in physical units,
 *   costs up to the scene probability ratio, initial state included).
 *   When they are the same LP and the cut sharing keeps them the same
 *   (`cut_sharing_mode = multicut | one_phi`), each TRAINING forward pass
 *   solves phase 0 in the first scene only and the other scenes adopt its
 *   solution (trial states, opex, objective, future cost; scaled by the
 *   probability ratio).  Otherwise a warning says why and the run
 *   continues as `off`.  The simulation pass always solves every scene.
 */
enum class SharedRootPhase : uint8_t
{
  off = 0,  ///< Every scene solves phase 0 (default)
  automatic = 1,  ///< Solve phase 0 once when the scenes share it ("auto")
};

inline constexpr auto shared_root_phase_entries =
    std::to_array<EnumEntry<SharedRootPhase>>({
        {.name = "off", .value = SharedRootPhase::off},
        {.name = "auto", .value = SharedRootPhase::automatic},
    });

[[nodiscard]] constexpr auto enum_entries(SharedRootPhase /*tag*/) noexcept
{
  return std::span {shared_root_phase_entries};
}

// ─── ExchangeabilityCheck ──────────────────────────────────────────────────

/**
 * @brief How the scenes are proven to share the same future
 *        (`cut_sharing_mode = one_phi | exchangeable`).
 *
 * - `input` (default): the INPUT check (`check_scene_exchangeability_input`,
 *   run by `gtopt_main` before any LP is built, O(data)): per phase t >= 1
 *   every scenario-indexed field (inline 3-D arrays and every input table
 *   with a `scenario` column) is compared between the scenes where no
 *   backward aperture overwrites it, together with the in-scene scenario
 *   probabilities, the per-scene boundary cuts and the user constraints'
 *   scenario domains.  The groups are written to `Scene.exchange_group`
 *   (or the declared ones verified); `one_phi` with more than one group
 *   is a validation WARNING naming the field, scene and phase (one_phi is
 *   kept: the cuts are shared across all scenes, an approximation,
 *   PLP-like).  When the
 *   scenes carry no group (the SDDP method run without `gtopt_main`),
 *   the start-up LP check `full` runs instead.
 * - `full`: the start-up LP check only (the behaviour before `input`):
 *   the phase LPs of every scene are compared (bounds, right-hand sides,
 *   costs and, for cells up to 5 M rows x cols, coefficients) with each
 *   backward aperture of each phase applied.
 * - `sample`: the LP check on every phase, at most three apertures per
 *   phase (the first, the middle and the last).
 * - `both`: `input`, then the LP check `full` as an audit; a scene pair
 *   shares cuts only when both checks put it in one group.
 * - Under `one_phi` the LP check never runs (costly; sharing is the
 *   user's choice): `full` / `sample` are ignored with a warning, `both`
 *   keeps its input check, and no result refuses the run.
 * - `off`: no check (`one_phi` only; `exchangeable` needs groups and
 *   refuses `off`).  The shared cuts are then valid only if the scenes do
 *   share the same future: the run says so in a warning.
 */
enum class ExchangeabilityCheck : uint8_t
{
  full = 0,  ///< LP check, every aperture of every phase
  sample = 1,  ///< LP check, first / middle / last aperture
  off = 2,  ///< No check (one_phi only)
  input = 3,  ///< Input-data check before the LP build (default)
  both = 4,  ///< Input check + LP check `full`
};

/// True when @p mode runs the input-data check.
[[nodiscard]] constexpr bool runs_input_exchangeability_check(
    ExchangeabilityCheck mode) noexcept
{
  return mode == ExchangeabilityCheck::input
      || mode == ExchangeabilityCheck::both;
}

inline constexpr auto exchangeability_check_entries =
    std::to_array<EnumEntry<ExchangeabilityCheck>>({
        {.name = "full", .value = ExchangeabilityCheck::full},
        {.name = "sample", .value = ExchangeabilityCheck::sample},
        {.name = "off", .value = ExchangeabilityCheck::off},
        {.name = "input", .value = ExchangeabilityCheck::input},
        {.name = "both", .value = ExchangeabilityCheck::both},
    });

[[nodiscard]] constexpr auto enum_entries(ExchangeabilityCheck /*tag*/) noexcept
{
  return std::span {exchangeability_check_entries};
}

// ─── CutAuditOracleMode ────────────────────────────────────────────────────

/**
 * @brief Run the independent cut-validity oracle during an SDDP solve.
 *
 * The oracle (`gtopt/sddp_cut_oracle.hpp`) checks every cut the backward
 * pass installs against the TRUE cost-to-go of the remaining phases,
 * computed without the SDDP cut code.  A diagnostic, not part of the
 * algorithm: it never changes a cut, a bound or the solution.
 *
 * - `off` (default): nothing runs.
 * - `sample`: one-step check at sampled states (the forward trial point,
 *   the corners of the state box and random interior points).  A cut of
 *   phase t is compared with the expected value of the phase t+1 LPs —
 *   their own cuts installed, every backward aperture solved, weights
 *   normalised over ALL apertures — at each sampled state.  Valid cuts
 *   pass by induction over the phases.  Cost: about one backward pass per
 *   sampled state and iteration, so it runs on real cases.
 * - `full`: exact check.  The phase LPs are stitched into the
 *   deterministic equivalent of the backward scenario tree and every cut
 *   is tested with one adversarial LP (`min_x Q(x) - cut(x)`), on the
 *   reachable states and on the state box; the reported lower bound is
 *   compared with the tree optimum.  The tree grows as the product of the
 *   aperture counts and the matrices are read coefficient by
 *   coefficient: small cases only (the run stops with an error past the
 *   oracle's size guards).
 */
enum class CutAuditOracleMode : uint8_t
{
  off = 0,  ///< No audit (default)
  sample = 1,  ///< One-step check at sampled states
  full = 2,  ///< Exact deterministic-equivalent check (small cases)
};

inline constexpr auto cut_audit_oracle_mode_entries =
    std::to_array<EnumEntry<CutAuditOracleMode>>({
        {.name = "off", .value = CutAuditOracleMode::off},
        {.name = "sample", .value = CutAuditOracleMode::sample},
        {.name = "full", .value = CutAuditOracleMode::full},
    });

[[nodiscard]] constexpr auto enum_entries(CutAuditOracleMode /*tag*/) noexcept
{
  return std::span {cut_audit_oracle_mode_entries};
}

// ─── CutFilterMode ─────────────────────────────────────────────────────────

/**
 * @brief Post-iteration filter that deletes dominated SDDP cuts (issue
 *, "fase A" — the exact box-dominance test).
 *
 * A cut `k` DOMINATES a cut `j` of the same (scene, phase) cell with the
 * same pivot α column when `k`'s hyperplane lies above `j`'s on the whole
 * state box (the frozen `StateVarLink::source_low/source_upp` domain):
 * the maximum defining Q̂ is unchanged on every feasible state, so the
 * deletion is exact — the lower bound does not move (see
 * `gtopt/cut_dominance_filter.hpp` for the proof).  Only optimality cuts
 * are candidates; feasibility cuts and the recent-iteration window
 * (`cut_filter_keep_recent_iters`) are never deleted, and boundary cuts
 * are model data (not stored cuts) so they are untouched by
 * construction.
 *
 * - `off` (default): nothing runs; byte-identical to the previous
 *   behaviour (all integration goldens hold unchanged).
 * - `dominance`: every `cut_filter_interval` iterations each over-threshold
 *   cell (more than `cut_filter_min_cell_cuts` stored optimality cuts) is
 *   swept in a round-robin schedule and its dominated cuts are deleted
 *   through the proven `SDDPCutManager::forget_cuts` path (LP rows, store
 *   and low-memory replay stay consistent).
 */
enum class CutFilterMode : uint8_t
{
  off = 0,  ///< No dominance filtering (default)
  dominance = 1,  ///< Exact box-dominance filter (fase A)
};

inline constexpr auto cut_filter_mode_entries =
    std::to_array<EnumEntry<CutFilterMode>>({
        {.name = "off", .value = CutFilterMode::off},
        {.name = "dominance", .value = CutFilterMode::dominance},
    });

[[nodiscard]] constexpr auto enum_entries(CutFilterMode /*tag*/) noexcept
{
  return std::span {cut_filter_mode_entries};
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

// ─── ApiStopAuth / ApiStatusMode (file-based run-control API) ──────────────

/**
 * @brief Which stop / sentinel files a run trusts
 *        (`sddp_options.api_stop_auth`).
 *
 *  - `owner` — default: the file must be a regular file (not a symlink,
 *    checked with lstat), owned by the uid running gtopt, not writable by
 *    others, and writable by its group only when that group is the user's
 *    primary group (user private groups: `touch` under umask 002).  Any
 *    other file is ignored, with one warning.
 *  - `any` — legacy: any directory entry of that name stops the run
 *    (symlinks followed, any owner, any mode).
 */
enum class ApiStopAuth : uint8_t
{
  owner = 0,  ///< Own regular file, not world-writable (default).
  any = 1,  ///< Legacy: existence only.
};

inline constexpr auto api_stop_auth_entries =
    std::to_array<EnumEntry<ApiStopAuth>>({
        {.name = "owner", .value = ApiStopAuth::owner},
        {.name = "any", .value = ApiStopAuth::any},
    });

[[nodiscard]] constexpr auto enum_entries(ApiStopAuth /*tag*/) noexcept
{
  return std::span {api_stop_auth_entries};
}

/**
 * @brief File mode of the run-control status files
 *        (`sddp_options.api_status_mode`: `solver_status.json`, its
 *        per-level copies).
 *
 *  - `owner` — default: 0600, independent of the umask.
 *  - `group` — 0640 (the members of the file's group may read it).
 *  - `umask` — legacy: 0666 & ~umask (0640 under a path sandbox).
 */
enum class ApiStatusMode : uint8_t
{
  owner = 0,  ///< 0600 (default).
  group = 1,  ///< 0640.
  umask = 2,  ///< Legacy: the umask (or the sandbox mode).
};

inline constexpr auto api_status_mode_entries =
    std::to_array<EnumEntry<ApiStatusMode>>({
        {.name = "owner", .value = ApiStatusMode::owner},
        {.name = "group", .value = ApiStatusMode::group},
        {.name = "umask", .value = ApiStatusMode::umask},
    });

[[nodiscard]] constexpr auto enum_entries(ApiStatusMode /*tag*/) noexcept
{
  return std::span {api_status_mode_entries};
}

}  // namespace gtopt
