/**
 * @file      sddp_method_helpers.cpp
 * @brief     SDDP free helpers: alpha lookup, forward sampling, scene weights,
 * Markov config
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Split out of sddp_method.cpp (pure move): the free functions of
 * sddp_method.hpp / sddp_common.hpp that do not need an SDDPMethod
 * (alpha state-variable lookup, weighted / resampled forward sampling,
 * cut-sharing and elastic-filter mode parsing, scene weights, convergence
 * gap, boundary-gap diagnostics, Markov-chain configuration).
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/decision_variable_lp.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/scene_exchangeability_input.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

// ─── Utilities ──────────────────────────────────────────────────────────────

// assign_padded / align_up moved to sddp_forward_pass.cpp

const StateVariable* find_alpha_state_var(const SimulationLP& sim,
                                          SceneIndex scene_index,
                                          PhaseIndex phase_index,
                                          SystemKind kind) noexcept
{
  auto svar = sim.state_variable(StateVariable::Key {
      .uid = sddp_alpha_uid,
      .col_name = sddp_alpha_col_name,
      .class_name = sddp_alpha_lp_class,
      .lp_key =
          {
              .scene_index = scene_index,
              .phase_index = phase_index,
              .kind = kind,
          },
  });
  return svar ? &svar->get() : nullptr;
}

const StateVariable* find_alpha_state_var(const SimulationLP& sim,
                                          SceneIndex scene_index,
                                          PhaseIndex phase_index,
                                          SceneIndex source_scene,
                                          SystemKind kind) noexcept
{
  // Multicut: the α column dedicated to `source_scene` is keyed by
  // `uid = sddp_alpha_uid + source_scene` (offset 0 == the legacy single α).
  const auto alpha_uid =
      sddp_alpha_uid + static_cast<Uid>(to_size(source_scene));
  auto svar = sim.state_variable(StateVariable::Key {
      .uid = alpha_uid,
      .col_name = sddp_alpha_col_name,
      .class_name = sddp_alpha_lp_class,
      .lp_key =
          {
              .scene_index = scene_index,
              .phase_index = phase_index,
              .kind = kind,
          },
  });
  return svar ? &svar->get() : nullptr;
}

const StateVariable* find_source_alpha_state_var(
    const SimulationLP& sim,
    const SDDPOptions& options,
    SceneIndex scene_index,
    PhaseIndex src_phase_index) noexcept
{
  if (options.cut_sharing == CutSharingMode::markov) {
    // Markov-chain SDDP: scene S's cut targets the Markov-STATE column
    // `varphi_{m(S)}` (uid = sddp_alpha_uid + m(S)) — the state index
    // rides the multicut overload's uid-offset scheme.  See
    // `docs/formulation/sddp-markov.md` §2/§6.
    return find_alpha_state_var(
        sim,
        scene_index,
        src_phase_index,
        /*source_scene=*/
        SceneIndex {static_cast<Index>(options.markov.state_of(scene_index))});
  }
  if (options.cut_sharing == CutSharingMode::multicut) {
    // Multicut: scene S's cut references S's OWN dedicated column
    // `varphi_S` (uid = sddp_alpha_uid + S) — PLP `plp-agrespd.f:94`
    // source-scenario indexing.
    return find_alpha_state_var(
        sim, scene_index, src_phase_index, /*source_scene=*/scene_index);
  }
  // Single-α modes: the legacy offset-0 lookup.
  return find_alpha_state_var(sim, scene_index, src_phase_index);
}

const StateVariable* find_user_alpha_state_var(const SimulationLP& sim,
                                               SceneIndex scene_index,
                                               PhaseIndex phase_index,
                                               Uid user_alpha_uid,
                                               SystemKind kind) noexcept
{
  // The user α is the AMPL `state`/`link` DecisionVariable registered under the
  // DEDICATED state class (`DecisionVariableLP::StateClassName` =
  // "UserStateVar", col_name = ValueName = "value") with `uid ==
  // user_alpha_uid`.  Distinct from the built-in α (`sddp_alpha_lp_class`), so
  // the two never collide.
  //
  // Unlike `find_alpha_state_var` (whose key carries the default `unknown`
  // scenario/stage uids, matching how the built-in α is registered), the user α
  // was registered with CONCRETE `scenario_uid` / `stage_uid` (via
  // `StateVariable::key(scenario, rep_stage, ...)` in
  // `DecisionVariableLP::build_cell_col`).  Those uids are not known here, so a
  // direct keyed `state_variable(Key)` lookup would miss.  Scan the cell's
  // (scene, phase, kind) map and match on the stable triple
  // `(class_name, uid, col_name)` instead — exactly one entry per cell.
  for (const auto& [key, svar] :
       sim.state_variables(scene_index, phase_index, kind))
  {
    if (key.class_name == DecisionVariableLP::StateClassName
        && key.uid == user_alpha_uid
        && key.col_name == DecisionVariableLP::ValueName)
    {
      return &svar;
    }
  }
  return nullptr;
}

namespace
{
/// SplitMix64 mixer (Steele/Lea/Flood; public domain) — tiny,
/// dependency-free, and platform-stable.  Deliberately used instead of
/// a `<random>` engine + distribution, whose output is
/// implementation-defined across standard libraries: the resampled
/// forward path must be bit-reproducible everywhere.
[[nodiscard]] constexpr std::uint64_t splitmix64(std::uint64_t x) noexcept
{
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31U);
}
}  // namespace

std::size_t sample_weighted_index(std::span<const double> weights,
                                  std::uint64_t iteration,
                                  std::uint64_t scene,
                                  std::uint64_t phase) noexcept
{
  const auto n = weights.size();
  if (n <= 1) {
    return 0;
  }
  // Hash chain over the key: each stage feeds the previous digest so
  // (iteration, scene, phase) decorrelate even when numerically small.
  std::uint64_t h = splitmix64(iteration + 1);
  h = splitmix64(h ^ splitmix64(scene + 0x51ULL));
  h = splitmix64(h ^ splitmix64(phase + 0xF0ULL));
  // 53 mantissa bits → uniform double in [0, 1).
  const double u = static_cast<double>(h >> 11U)
      * 0x1.0p-53;  // NOLINT(cppcoreguidelines-avoid-magic-numbers)

  double total = 0.0;
  for (const double w : weights) {
    total += std::max(w, 0.0);
  }
  if (!(total > 0.0)) {
    // Degenerate weights (all-zero / negative): uniform fallback.
    return std::min(static_cast<std::size_t>(u * static_cast<double>(n)),
                    n - 1);
  }
  // Inverse-CDF walk; the final index absorbs any FP residue so the
  // draw always lands in range.
  double acc = 0.0;
  for (std::size_t i = 0; i + 1 < n; ++i) {
    acc += std::max(weights[i], 0.0) / total;
    if (u < acc) {
      return i;
    }
  }
  return n - 1;
}

SceneIndex sample_forward_realization(const SimulationLP& sim,
                                      IterationIndex iteration_index,
                                      SceneIndex scene_index,
                                      PhaseIndex phase_index) noexcept
{
  const auto n = static_cast<std::size_t>(sim.scene_count());
  if (n <= 1) {
    return SceneIndex {0};
  }
  // Single shared mass derivation (`scene_probability_masses`): the
  // sampled measure is the SAME `p_s` the M4/MK1 pricing folds, so the
  // UB estimate and the LB certificate speak about one process.
  const auto probs = scene_probability_masses(sim);
  const auto drawn = sample_weighted_index(
      probs,
      static_cast<std::uint64_t>(gtopt::uid_of(iteration_index)),
      static_cast<std::uint64_t>(to_size(scene_index)),
      static_cast<std::uint64_t>(to_size(phase_index)));
  return SceneIndex {static_cast<Index>(drawn)};
}

ResampledCutRoute resampled_cut_route(CutSharingMode mode,
                                      SceneIndex scene_index,
                                      std::optional<SceneIndex> sampled,
                                      std::span<const double> masses) noexcept
{
  const ResampledCutRoute own {
      .realization = scene_index,
      .alpha_source = scene_index,
      .scale = 1.0,
  };
  if (!sampled.has_value() || *sampled == scene_index
      || mode != CutSharingMode::multicut)
  {
    return own;
  }
  const auto s = to_size(scene_index);
  const auto r = to_size(*sampled);
  if (s >= masses.size() || r >= masses.size()) {
    return own;
  }
  const double p_s = masses[s];
  const double p_r = masses[r];
  if (!(p_s > 0.0) || !(p_r > 0.0)) {
    return own;
  }
  return {
      .realization = *sampled,
      .alpha_source = *sampled,
      .scale = p_r / p_s,
  };
}

std::vector<std::pair<ColIndex, Uid>> alpha_cols_on_cell(
    const SimulationLP& sim,
    SceneIndex scene_index,
    PhaseIndex phase_index,
    SystemKind kind)
{
  // Walk until the first uid gap — deliberately NOT capped at
  // `scene_count()`: the terminal φ-expectation layout
  // (`BoundaryCutsMode::phi_expectation`) registers NVarPhi columns,
  // and NVarPhi (the boundary CSV's plane-hydrology count, e.g. 28)
  // may exceed the run's scene count (e.g. 18).  A scene-count cap
  // would hide the tail columns from `apply_alpha_floor` /
  // `bound_alpha_for_cut`, leaving their bootstrap pins `[0,0]`
  // permanently in place.  Every layout keeps its α uids contiguous
  // from `sddp_alpha_uid`, so the first-gap stop is exact.
  std::vector<std::pair<ColIndex, Uid>> cols;
  for (SceneIndex src {0};; ++src) {
    const auto* svar =
        find_alpha_state_var(sim, scene_index, phase_index, src, kind);
    if (svar == nullptr) {
      break;  // contiguous α uids from sddp_alpha_uid — first gap ends it
    }
    const Uid alpha_uid = sddp_alpha_uid + static_cast<Uid>(to_size(src));
    cols.emplace_back(svar->col(), alpha_uid);
  }
  return cols;
}

CutSharingMode parse_cut_sharing_mode(std::string_view name)
{
  // Loud failure on the modes REMOVED 2026-07-08 (accumulate /
  // broadcast_mean / expected / max): a silent `value_or(none)` would
  // let a config that previously selected a KNOWN-INVALID broadcast
  // degrade without any signal.  Unknown names are hard errors too
  // (`require_enum` lists the valid spellings).
  if (is_removed_cut_sharing_mode_name(name)) {
    const auto msg = removed_cut_sharing_mode_message(name);
    SPDLOG_ERROR("{}", msg);
    throw std::invalid_argument(msg);
  }
  return require_enum<CutSharingMode>("cut_sharing_mode", name);
}

ElasticFilterMode parse_elastic_filter_mode(std::string_view name)
{
  // Unrecognised name falls back to the option default
  // (`[sddp] elastic-mode` of the defaults file), so the fallback can never
  // drift from it.
  return enum_from_name<ElasticFilterMode>(name).value_or(
      PlanningOptionsLP::default_sddp_elastic_mode);
}

// ─── Free utility functions ──────────────────────────────────────────────────

std::vector<double> compute_scene_weights(
    std::span<const SceneLP> scenes,
    std::span<const uint8_t> scene_feasible,
    ProbabilityRescaleMode rescale_mode)
{
  const auto num_scenes = scene_feasible.size();
  std::vector<double> weights(num_scenes, 0.0);
  double total = 0.0;

  for (const auto& [si, feasible] : enumerate(scene_feasible)) {
    if (feasible == 0U) {
      continue;  // Infeasible → weight stays 0
    }
    if (si < scenes.size()) {
      for (const auto& sc : scenes[si].scenarios()) {
        weights[si] += sc.probability_factor();
      }
    }
    if (weights[si] <= 0.0) {
      weights[si] = 1.0;  // fallback equal weight
    }
    total += weights[si];
  }

  // Runtime rescaling: normalize feasible-scene weights to sum 1.0
  if (rescale_mode == ProbabilityRescaleMode::runtime && total > 0.0) {
    for (auto& w : weights) {
      w /= total;
    }
  } else if (total > 0.0) {
    // Non-runtime modes: use raw probability weights (no re-normalization)
    // but still handle the all-infeasible fallback below
  } else {
    // All infeasible or zero probability → equal weight among feasible
    int feasible_count = 0;
    for (const auto& [si, feasible] : enumerate(scene_feasible)) {
      if (feasible != 0U) {
        ++feasible_count;
      }
    }
    if (feasible_count > 0) {
      const double eq_w = 1.0 / static_cast<double>(feasible_count);
      for (const auto& [si, feasible] : enumerate(scene_feasible)) {
        if (feasible != 0U) {
          weights[si] = eq_w;
        }
      }
    }
  }

  return weights;
}

double compute_convergence_gap(double upper_bound, double lower_bound) noexcept
{
  const double denom = std::max(1.0, std::abs(upper_bound));
  return (upper_bound - lower_bound) / denom;
}

BoundaryGapDiagnostics compute_boundary_gap_diagnostics(
    double upper_bound,
    double lower_bound,
    double terminal_future_cost,
    double alpha_offset,
    double expected_abs_opex,
    bool terminal_in_ub) noexcept
{
  // UB = E[stage costs] + c̄ (+ E[Φ'] when the terminal term is not
  // stripped).  UB* = E[stage costs] + c̄ + E[Φ'] = E[stage costs + Φ].
  const double corrected_ub =
      terminal_in_ub ? upper_bound : upper_bound + terminal_future_cost;
  const double opex = upper_bound - alpha_offset
      - (terminal_in_ub ? terminal_future_cost : 0.0);
  return BoundaryGapDiagnostics {
      .active = true,
      .terminal_in_ub = terminal_in_ub,
      .terminal_future_cost = terminal_future_cost,
      .alpha_offset = alpha_offset,
      .expected_opex = opex,
      .expected_abs_opex = expected_abs_opex,
      .corrected_upper_bound = corrected_ub,
      .corrected_gap = compute_convergence_gap(corrected_ub, lower_bound),
      .overestimation = lower_bound - corrected_ub,
  };
}

// ─── Markov-chain SDDP configuration (cut_sharing = markov) ─────────────────

// Free-function implementation declared in <gtopt/sddp_types.hpp> —
// THE single per-scene probability-mass derivation shared by the
// M4/MK1 pricing and the resampled forward draw.  See the header doc
// for the (single) fallback rule.
std::vector<double> scene_probability_masses(const SimulationLP& sim)
{
  const auto& scenes = sim.scenes();
  std::vector<double> masses;
  masses.reserve(scenes.size());
  double total = 0.0;
  for (const auto& scene : scenes) {
    // `SceneLP::probability_factor()` already folds the scene's
    // scenarios; clamp negative data to 0.
    const double p = std::max(scene.probability_factor(), 0.0);
    masses.push_back(p);
    total += p;
  }
  if (!(total > 0.0)) {
    // EVERY scene degenerate → uniform masses.  A single zero-mass
    // scene among positive ones deliberately stays 0 (see header doc).
    std::ranges::fill(masses, 1.0);
  }
  return masses;
}

MarkovChainConfig make_markov_config(std::vector<int> state_of_scene,
                                     std::vector<double> transition)
{
  MarkovChainConfig config {
      .state_of_scene = std::move(state_of_scene),
      .transition = std::move(transition),
  };
  // M is the integer square root of the transition length; a non-square
  // length leaves `num_states² != transition.size()`, which
  // `validate_markov_config` reports.
  const auto len = config.transition.size();
  config.num_states = static_cast<std::size_t>(
      std::llround(std::sqrt(static_cast<double>(len))));
  return config;
}

std::optional<std::string> validate_markov_config(
    const MarkovChainConfig& markov, std::size_t num_scenes)
{
  const auto m = markov.num_states;
  if (m < 1) {
    return "markov: num_states must be >= 1 (markov_transition is "
           "missing or empty)";
  }
  if (markov.transition.size() != m * m) {
    return std::format(
        "markov: markov_transition length {} is not a perfect square "
        "(expected M*M for M={})",
        markov.transition.size(),
        m);
  }
  if (markov.state_of_scene.size() != num_scenes) {
    return std::format(
        "markov: markov_states has {} entries but the simulation has "
        "{} scene(s)",
        markov.state_of_scene.size(),
        num_scenes);
  }
  std::vector<std::size_t> scenes_per_state(m, 0);
  for (const auto& [si, state] : enumerate(markov.state_of_scene)) {
    if (state < 0 || std::cmp_greater_equal(state, m)) {
      return std::format(
          "markov: markov_states[{}] = {} is out of range [0, {})",
          si,
          state,
          m);
    }
    ++scenes_per_state[static_cast<std::size_t>(state)];
  }
  for (std::size_t state = 0; state < m; ++state) {
    if (scenes_per_state[state] == 0) {
      return std::format(
          "markov: state {} has no assigned scene — its mass pi is 0 "
          "and the w = p_s*P/pi pricing divides by it (every state in "
          "[0, M) must appear in markov_states)",
          state);
    }
  }
  constexpr double kRowSumTol = 1.0e-6;
  for (std::size_t row = 0; row < m; ++row) {
    double row_sum = 0.0;
    for (std::size_t col = 0; col < m; ++col) {
      const double v = markov.probability(row, col);
      if (!std::isfinite(v) || v < 0.0) {
        return std::format(
            "markov: markov_transition[{}][{}] = {} must be finite and "
            ">= 0",
            row,
            col,
            v);
      }
      row_sum += v;
    }
    if (std::abs(row_sum - 1.0) > kRowSumTol) {
      return std::format(
          "markov: markov_transition row {} sums to {} (must be 1 "
          "within {})",
          row,
          row_sum,
          kRowSumTol);
    }
  }
  return std::nullopt;
}

std::vector<double> markov_alpha_weights(const SimulationLP& sim,
                                         const MarkovChainConfig& markov,
                                         SceneIndex scene_index)
{
  // w_{s,m'} = p_s · P[m(s)][m'] / pi_{m'}  (theorem MK1,
  // docs/formulation/sddp-markov.md §2).  pi_{m'} is the state's total
  // scene mass; validate_markov_config guarantees every state has an
  // assigned scene, and `scene_probability_masses` guarantees positive
  // masses unless individual scenes carry genuinely zero probability.
  const auto masses = scene_probability_masses(sim);
  const auto m = markov.num_states;

  std::vector<double> state_mass(m, 0.0);
  for (const auto& [si, state] : enumerate(markov.state_of_scene)) {
    if (si < masses.size()) {
      state_mass[static_cast<std::size_t>(state)] += masses[si];
    }
  }

  const auto s = to_size(scene_index);
  const auto from = markov.state_of(scene_index);
  const double p_s = masses[s];

  std::vector<double> weights(m, 0.0);
  for (std::size_t to = 0; to < m; ++to) {
    // A zero-mass state (every assigned scene degenerate) is
    // unreachable under the folded measure — price its column 0
    // instead of dividing by 0.
    weights[to] = state_mass[to] > 0.0
        ? p_s * markov.probability(from, to) / state_mass[to]
        : 0.0;
  }
  return weights;
}

}  // namespace gtopt
