/**
 * @file      sddp_method.cpp
 * @brief     SDDP (Stochastic Dual Dynamic Programming) method implementation
 * @date      2026-03-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the forward/backward iterative decomposition with multi-scene
 * support, iterative feasibility backpropagation, and optimality cut sharing.
 * See sddp_method.hpp for the algorithm description and the free-function
 * building blocks declared there.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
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

// ─── Kappa threshold checking ───────────────────────────────────────────────

namespace
{

/// Format a range of formattable values as a comma-separated string.
template<typename Range>
[[nodiscard]] std::string join_values(const Range& values)
{
  std::string result;
  bool first = true;
  for (const auto& v : values) {
    if (!first) {
      result += ", ";
    }
    result += std::format("{}", v);
    first = false;
  }
  return result;
}

}  // namespace

// ─── SDDPMethod ─────────────────────────────────────────────────────────────

SDDPMethod::SDDPMethod(PlanningLP& planning_lp, SDDPOptions opts) noexcept
    : m_planning_lp_(planning_lp)
    , m_options_(std::move(opts))
    , m_aperture_cache_(
          [&] -> ApertureDataCache
          {
            // Skip aperture cache in simulation mode (no backward pass)
            if (m_options_.max_iterations <= 0) {
              return {};
            }
            const auto dir = planning_lp.options().sddp_aperture_directory();
            if (dir.empty()) {
              return {};
            }
            // Resolve relative aperture directory against input_directory
            std::filesystem::path dir_path {dir};
            if (dir_path.is_relative()) {
              dir_path =
                  std::filesystem::path {
                      planning_lp.options().input_directory()}
                  / dir_path;
            }
            return ApertureDataCache {dir_path};
          }())
    , m_label_maker_ {}
{
  // Cut coefficient filter (`cut_coeff_filter.hpp`): process-wide, read
  // by `LinearInterface::add_cut_row` / `filter_cut_row` at every cut
  // install.
  set_cut_coeff_filter_settings({
      .rel_eps = m_options_.cut_coeff_rel_eps,
      .safe_drop = m_options_.cut_coeff_safe_drop,
  });
}

double SDDPMethod::effective_pool_cpu_factor() const noexcept
{
  // Explicit user setting always wins.
  if (m_options_.pool_cpu_factor_user_set) {
    return m_options_.pool_cpu_factor;
  }

  // Scene-aware auto default (see header doc): the async backward pass
  // spawns num_scenes × aperture-chunks concurrent tasks, so a run with
  // enough scenes already saturates every core.  Above the machine-scaled
  // threshold the historical 4× over-commit only buys scheduler/futex
  // contention (A/B: ~4% slower at 18/30 scenes), so cap to 1.0.  Below
  // it, keep the resolved over-commit to hide clone-mutex / solver
  // blocking on few-task runs.
  const auto num_scenes =
      static_cast<unsigned>(planning_lp().simulation().scene_count());
  const auto scene_threshold = std::max(2U, physical_concurrency() / 4U);
  return num_scenes >= scene_threshold ? 1.0 : m_options_.pool_cpu_factor;
}

bool SDDPMethod::check_sentinel_stop() const
{
  if (m_options_.sentinel_file.empty()) {
    return false;
  }
  return stop_file_requested(m_options_.sentinel_file,
                             m_options_.api_stop_auth,
                             m_sentinel_warned_,
                             "sentinel file");
}

bool SDDPMethod::check_api_stop_request() const
{
  if (m_options_.api_stop_request_file.empty()) {
    return false;
  }
  return stop_file_requested(m_options_.api_stop_request_file,
                             m_options_.api_stop_auth,
                             m_api_stop_warned_,
                             "API stop file");
}

bool SDDPMethod::should_stop() const
{
  if (m_in_simulation_) {
    // The simulation pass is the output a graceful stop saves, so it
    // ignores one; a fast stop (second SIGTERM / SIGHUP) skips the
    // optional outputs and must also end a simulation pass already
    // running — e.g. one stuck in a long forward backtrack (2026-12-06:
    // the second SIGTERM was ignored, SIGKILL was needed).
    return ProcessControl::instance().fast_stop_requested();
  }
  // ProcessControl: SIGTERM / SIGINT / SIGHUP via the signal manager,
  // the same cooperative stop as the sentinel file (PLP userstop).
  return m_stop_requested_.load() || check_sentinel_stop()
      || check_api_stop_request()
      || ProcessControl::instance().stop_requested();
}

bool SDDPMethod::external_stop_requested() const
{
  return check_sentinel_stop() || check_api_stop_request()
      || ProcessControl::instance().stop_requested();
}

bool SDDPMethod::backtrack_stop_requested() const
{
  if (!m_in_simulation_) {
    return should_stop();
  }
  if (ProcessControl::instance().fast_stop_requested()) {
    return true;
  }
  if (m_options_.stop_simulation_mode == StopSimulationMode::full) {
    return false;
  }
  return m_sim_after_stop_.load() || external_stop_requested();
}

// ── Nonanticipative scene merge vs SDDP options ────────────────────────────

namespace
{

[[nodiscard]] auto nonanticipative_error(const SceneMerge& merge,
                                         std::string_view option,
                                         std::string_view why) -> Error
{
  return Error {
      .code = ErrorCode::InvalidInput,
      .message = std::format(
          "decision_variable '{}': `nonanticipative: true` merges {} scenes "
          "into one LP scene, which is incompatible with {} — {} (not "
          "supported; drop the option or the flag)",
          merge.variables.front(),
          merge.original_scenes.size(),
          option,
          why),
  };
}

}  // namespace

auto nonanticipative_cut_load_error(const SimulationLP& sim,
                                    std::string_view what)
    -> std::optional<Error>
{
  const auto& merge = sim.scene_merge();
  if (!merge.has_value()) {
    return std::nullopt;
  }
  return nonanticipative_error(
      *merge,
      what,
      "a cut file identifies each state coefficient by (class, variable, "
      "uid) without its scenario, so it cannot address the per-scenario "
      "state columns of the merged scene");
}

auto validate_nonanticipative_sddp(const SimulationLP& sim,
                                   const SDDPOptions& opts)
    -> std::optional<Error>
{
  const auto& merge = sim.scene_merge();
  if (!merge.has_value()) {
    return std::nullopt;
  }

  // Backward apertures.  The deterministic backward pass re-solves the
  // merged LP, so its cuts are exact over the joint state of every
  // scenario; the aperture pass perturbs only the scene's FIRST scenario
  // (`scenarios().front()` base convention) and would build cuts for a
  // different process.  Apertures are active exactly when they are not
  // switched off (`apertures = []` / `num_apertures = 0`) and
  // `resolve_effective_apertures` yields a non-empty pool;
  // `aperture_selection_mode` and `aperture_chunk_mode` only subselect /
  // group that pool.
  Array<Aperture> owned;
  const auto effective = opts.apertures_requested()
      ? resolve_effective_apertures(
            sim.apertures(), sim.scenarios(), opts.apertures, owned, "SDDP")
      : std::nullopt;
  if (effective.has_value() && !effective->empty()) {
    const auto source = opts.apertures.has_value()
        ? std::format("sddp_options.apertures ({} apertures)",
                      effective->size())
        : std::format(
              "SDDP backward apertures (aperture_array: {} "
              "apertures, selected per phase by Phase.apertures / "
              "num_apertures)",
              effective->size());
    return nonanticipative_error(
        *merge,
        source,
        "the aperture pass perturbs only the first scenario of a scene, so "
        "its cuts would not represent the merged scenes; set "
        "sddp_options.apertures = [] or num_apertures = 0 (pure Benders "
        "backward pass)");
  }

  if (opts.cut_sharing == CutSharingMode::markov) {
    return nonanticipative_error(
        *merge,
        "cut_sharing_mode = markov",
        "markov_states assigns one Markov state per original scene, but "
        "the merged run has a single scene");
  }

  if (!opts.boundary_cuts_file.empty()
      && opts.boundary_cuts_mode != BoundaryCutsMode::noload)
  {
    return nonanticipative_error(
        *merge,
        std::format("boundary cuts ('{}')", opts.boundary_cuts_file),
        "the cut alpha of a scene LP is tied to its first scenario's state, "
        "so the future cost of the other merged scenarios would be lost");
  }

  if (opts.recovery_mode >= RecoveryMode::cuts) {
    if (!opts.cuts_input_file.empty()) {
      return nonanticipative_cut_load_error(
          sim, std::format("cuts_input_file '{}'", opts.cuts_input_file));
    }
    if (opts.cut_recovery_mode != HotStartMode::none
        && (!opts.cuts_output_file.empty()
            || !opts.hot_start_cut_directory.empty()))
    {
      return nonanticipative_cut_load_error(
          sim,
          std::format("cut_recovery_mode = {} (hot start from '{}')",
                      enum_name(opts.cut_recovery_mode),
                      opts.hot_start_cut_directory.empty()
                          ? opts.cuts_output_file
                          : opts.hot_start_cut_directory));
    }
  }
  return std::nullopt;
}

// ── Coefficient updates ─────────────────────────────────────────────────────

auto SDDPMethod::validate_inputs() const -> std::optional<Error>
{
  const auto& sim = planning_lp().simulation();
  if (sim.scenes().empty()) {
    return Error {
        .code = ErrorCode::InvalidInput,
        .message = "No scenes in simulation",
    };
  }
  if (sim.phases().size() < 2) {
    return Error {
        .code = ErrorCode::InvalidInput,
        .message = "SDDP requires at least 2 phases",
    };
  }
  return validate_nonanticipative_sddp(sim, m_options_);
}

void SDDPMethod::populate_future_cost_output()
{
  // Publish the per-scene α-rebase constants c̄ onto the persistent
  // SimulationLP so `FutureCostLP::add_to_output` can SELF-FIND them at write
  // time (the α columns themselves are read straight from the persistent
  // state-variable registry via `alpha_cols_on_cell`).  Called at the END of
  // solve(), sync + async.  Read-only w.r.t. the LP (no bound/row/col change →
  // SDDP bounds unaffected).  Works under ALL low_memory modes: the simulation
  // outlives the per-cell LP rebuild that `write_out` performs under compress,
  // unlike the former per-cell FutureCostLP stash.
  auto& sim = planning_lp().simulation();
  StrongIndexVector<SceneIndex, double> offsets(
      static_cast<std::size_t>(sim.scene_count()), 0.0);
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    offsets[si] = scene_alpha_offset(si);
  }
  sim.set_alpha_offsets(std::move(offsets));
}

auto SDDPMethod::initialize_solver() -> std::expected<void, Error>
{
  if (m_initialized_) {
    SPDLOG_DEBUG("SDDP: already initialized, skipping re-initialization");
    return {};
  }

  // `ensure_initialized()` (cascade cut inheritance) reaches here without
  // `solve()`'s validate_inputs(): re-check the nonanticipative merge.
  if (auto err =
          validate_nonanticipative_sddp(planning_lp().simulation(), m_options_))
  {
    return std::unexpected(std::move(*err));
  }

  SPDLOG_INFO("SDDP: initializing solver (no initial solve pass)");

  // Clamp ``min_iterations`` to ``max_iterations`` so any user-set
  // ``min_iterations`` cannot stretch a deliberately tiny run
  // (e.g. ``max_iterations = 0`` for simulation-only mode, or
  // ``max_iterations = 1`` for fast integration tests).  The current
  // default (``min_iterations = 1``) only matters for users who
  // explicitly bump it (cascade L0 sets ``min_iterations = 3``).
  // Silent in INFO; promoted to DEBUG so the `--trace` log records
  // the clamp.
  if (m_options_.min_iterations > m_options_.max_iterations) {
    SPDLOG_DEBUG("SDDP: clamping min_iterations {} → {} (max_iterations cap)",
                 m_options_.min_iterations,
                 m_options_.max_iterations);
    m_options_.min_iterations = m_options_.max_iterations;
  }

  const auto init_start = std::chrono::steady_clock::now();

  const auto& sim = planning_lp().simulation();
  const auto num_scenes = sim.scene_count();
  const auto num_phases = sim.phase_count();

  SPDLOG_INFO("SDDP: {} scene(s), {} phase(s)", num_scenes, num_phases);

  // Informational note for multicut with non-uniform scene probabilities:
  // since the M4 pricing fix (2026-07-08, Prop. M4 in
  // `docs/formulation/sddp-cut-validity.md` §8) every `varphi_r` in
  // scene-s's LP is priced at `w_r = p_s` (`alpha_unit_cost`), which makes
  // the recursion the Bellman recursion of the process resampled with
  // measure q_r = p_r — a certified LB for that process for ANY
  // probability vector, so the former theorem-M3 WARN is obsolete.  The
  // INFO reminds operators that the forward UB still simulates PERSISTENT
  // per-scene paths, so LB and UB refer to different processes on
  // heterogeneous scenes (Corollary M2 — a transient LB > UB there is a
  // process mismatch, not a cut bug).
  if (m_options_.cut_sharing == CutSharingMode::multicut && num_scenes > 1) {
    double min_prob = std::numeric_limits<double>::infinity();
    double max_prob = 0.0;
    for (const auto& scene : sim.scenes()) {
      double prob = 0.0;
      for (const auto& sc : scene.scenarios()) {
        prob += sc.probability_factor();
      }
      min_prob = std::min(min_prob, prob);
      max_prob = std::max(max_prob, prob);
    }
    constexpr double kUniformRelTol = 1.0e-9;
    if (max_prob - min_prob > kUniformRelTol * std::max(1.0, max_prob)) {
      SPDLOG_INFO(
          "SDDP: cut_sharing=multicut with non-uniform scene probabilities "
          "(min={}, max={} over {} scenes) — varphi columns are priced per "
          "Prop. M4 (w_r = p_s, the owning scene's normalized probability), "
          "so the LB is certified for the process resampled with measure "
          "q_r = p_r (docs/formulation/sddp-cut-validity.md §8).  The "
          "forward UB still simulates persistent per-scene paths; on "
          "heterogeneous scenes LB and UB refer to different processes "
          "(Corollary M2).",
          min_prob,
          max_prob,
          num_scenes);
    }
  }

  // Markov-chain SDDP (cut_sharing = markov): hard-validate the
  // configuration, then WARN on multi-scene states — theorem MK1
  // (`docs/formulation/sddp-markov.md` §3) certifies those as
  // valid-but-loose ONLY under A2 (non-negative stage costs): all
  // within-state cuts land on the shared `varphi_{m'}`, whose family
  // converges to the max of the per-scene folded tails, strictly below
  // the state sum the pricing targets.  Singleton states are the exact
  // certified configuration.
  if (m_options_.cut_sharing == CutSharingMode::markov) {
    if (auto err = validate_markov_config(m_options_.markov,
                                          static_cast<std::size_t>(num_scenes)))
    {
      SPDLOG_ERROR("SDDP: {}", *err);
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::move(*err),
      });
    }
    std::vector<std::size_t> scenes_per_state(m_options_.markov.num_states, 0);
    for (const auto state : m_options_.markov.state_of_scene) {
      ++scenes_per_state[static_cast<std::size_t>(state)];
    }
    for (const auto& [state, count] : enumerate(scenes_per_state)) {
      if (count > 1) {
        SPDLOG_WARN(
            "SDDP: cut_sharing=markov state {} has {} scenes sharing "
            "one varphi column — the cut family converges to the MAX "
            "of the within-state folded tails, not the within-state "
            "expectation, so the LB is valid-but-loose and only under "
            "non-negative stage costs (theorem MK1 §3, "
            "docs/formulation/sddp-markov.md).  Use one scene per "
            "state for the exact certified configuration.",
            state,
            count);
      }
    }
  }

  // AR(1) inflow models × dual-shared apertures (Lemma AP2's bound-only
  // premise, docs/formulation/sddp-cut-validity.md §6): the dual-shared
  // synthesis prices COLUMN-BOUND deltas only, but an AR-mode flow's
  // aperture hydrology enters through the AR equality-row RHS
  // (`FlowLP::update_aperture`), so a synthesized intercept would
  // silently drop the `yᵀΔb` row term — an invalid, possibly over-tight
  // cut (ledger F12).  The in-chunk row-touch gate
  // (`solve_apertures_for_phase`) would fall back to exact solves
  // anyway; downgrade to `warm` up front so the run pays the
  // exact-solve cost deliberately and the log says why.  The gate stays
  // as belt-and-braces for AR flows the planning scan cannot see (e.g.
  // aperture-system elements).
  if (m_options_.aperture_solve_mode == ApertureSolveMode::dual_shared
      || m_options_.aperture_solve_mode == ApertureSolveMode::screened)
  {
    const bool has_ar_inflow = std::ranges::any_of(
        planning_lp().planning().system.flow_array,
        [](const auto& f) { return f.inflow_model.has_value(); });
    if (has_ar_inflow) {
      SPDLOG_WARN(
          "SDDP: aperture_solve_mode={} with an active Flow.inflow_model — "
          "dual-shared synthesis prices column-bound deltas only and cannot "
          "price the AR row-RHS hydrology (the y·Δb term of Lemma AP2); "
          "downgrading to aperture_solve_mode=warm (exact per-aperture "
          "solves).  See docs/formulation/sddp-cut-validity.md §6.",
          enum_name(m_options_.aperture_solve_mode));
      m_options_.aperture_solve_mode = ApertureSolveMode::warm;
    }
  }

  // Dependent-hydrology stages (`Stage.dependent_hydrology`): a skipped
  // Flow keeps the inflow its aperture clone inherited, which must be the
  // inflow of the scene being solved.  `forward_sampling = resampled`
  // keeps that premise: it does not re-draw a phase that keeps the
  // scene's own hydrology (`phase_keeps_scene_hydrology`, applied in the
  // forward pass).  An `aperture_system_file` breaks it: it clones a
  // different LP, built from that system's own schedule data.
  // Fall back to `off` (every flow follows the aperture) and say so.
  if (m_options_.dependent_hydrology_mode != DependentHydrologyMode::off) {
    const auto& sim = planning_lp().simulation();
    const bool flagged = std::ranges::any_of(
        sim.phases(),
        [](const auto& phase)
        {
          return std::ranges::any_of(
              phase.stages(),
              [](const auto& stage) { return stage.is_dependent_hydrology(); });
        });
    if (flagged) {
      const bool aperture_system = std::ranges::any_of(
          iota_range<SceneIndex>(0, sim.scene_count()),
          [&](const auto si)
          {
            return std::ranges::any_of(
                iota_range<PhaseIndex>(0, sim.phase_count()),
                [&](const auto pi)
                { return planning_lp().aperture_system(si, pi) != nullptr; });
          });
      // A cut of a dependent stage is conditional on the solving scene's
      // own inflows.  `none` keeps it in that scene and `multicut` puts it
      // on that scene's own column; a pooled mode (markov: one column per
      // Markov state) would bind the state's other scenes with it.
      const bool pooled_cuts = m_options_.cut_sharing != CutSharingMode::none
          && m_options_.cut_sharing != CutSharingMode::multicut;
      // An AR(1) Flow takes its row RHS from the aperture's own previous
      // stage value, while a skipped stage keeps the scene's inflow in
      // the lag column: the two do not combine.
      const bool ar_flows = std::ranges::any_of(
          planning_lp().planning().system.flow_array,
          [](const auto& f) { return f.inflow_model.has_value(); });
      if (aperture_system || pooled_cuts || ar_flows) {
        std::string reason;
        if (aperture_system) {
          reason = "an aperture_system_file does not give";
        } else if (pooled_cuts) {
          reason = std::format(
              "cut_sharing={} breaks (its cuts are pooled across scenes)",
              enum_name(m_options_.cut_sharing));
        } else {
          reason = "a Flow.inflow_model (AR lag) does not give";
        }
        SPDLOG_WARN(
            "SDDP: dependent_hydrology_mode={} needs the aperture LP and "
            "its cut to stay with the solving scene's own inflows, which "
            "{}; using dependent_hydrology_mode=off (every flow follows "
            "the aperture in every stage).",
            enum_name(m_options_.dependent_hydrology_mode),
            reason);
        m_options_.dependent_hydrology_mode = DependentHydrologyMode::off;
      }
    }
    if (flagged
        && m_options_.dependent_hydrology_mode != DependentHydrologyMode::off)
    {
      // An aperture feasibility cut of a dependent stage is conditional on
      // the solving scene's own (non re-drawn) inflows: not valid for the
      // other scenes.
      if (m_options_.aperture_fcut_sharing) {
        SPDLOG_WARN(
            "SDDP: aperture_fcut_sharing is switched off: with "
            "dependent-hydrology stages an aperture feasibility cut depends "
            "on the solving scene's own inflows.");
        m_options_.aperture_fcut_sharing = false;
      }
      const auto n_indep = std::ranges::count_if(
          planning_lp().planning().system.flow_array,
          [](const auto& f)
          { return f.independent_hydrology.value_or(false); });
      if (n_indep == 0) {
        SPDLOG_WARN(
            "SDDP: stages are flagged dependent_hydrology but no Flow is "
            "marked independent_hydrology: every aperture of those stages "
            "solves the scene's own LP (plain Benders cut).");
      } else {
        SPDLOG_INFO(
            "SDDP: dependent_hydrology_mode={} — apertures of flagged stages "
            "re-draw {} independent Flow(s) only",
            enum_name(m_options_.dependent_hydrology_mode),
            n_indep);
      }
    }
  }

  // integer_cuts=strengthened is wired into the pure-Benders backward
  // pass ONLY (sddip doc §6.4); with apertures configured the aperture
  // path wins and emits LP-relaxation cuts (`relax_integers()` per
  // clone — valid but convexified, ledger F5), so the option is inert
  // except on aperture-resolution fallbacks.  Tell the user (soundness
  // review §3b).
  if (m_options_.integer_cuts == IntegerCutsMode::strengthened
      && m_options_.apertures.has_value() && m_options_.apertures_requested())
  {
    SPDLOG_INFO(
        "SDDP: integer_cuts=strengthened applies only to the pure-Benders "
        "backward path; with apertures configured the backward pass emits "
        "LP-relaxation aperture cuts instead (sddip doc §6.4) — the "
        "strengthened intercept fires only on scenes/phases that fall "
        "back to the pure-Benders path");
  }

  // markov × resampled forward sampling: `sample_forward_realization`
  // draws i.i.d. with measure q_r = p_r, NOT Markov transitions — the
  // forward UB estimates the stagewise-independent process while the
  // markov LB certifies the Markov-modulated one.  Cut validity is
  // unaffected; the reported gap compares two different processes
  // (soundness review §5a; `docs/formulation/sddp-markov.md` §5).
  if (m_options_.cut_sharing == CutSharingMode::markov
      && m_options_.forward_sampling == ForwardSamplingMode::resampled)
  {
    SPDLOG_WARN(
        "SDDP: cut_sharing=markov with forward_sampling=resampled — the "
        "forward re-draw is i.i.d. (q_r = p_r), not Markov-modulated, so "
        "the UB estimates a different process than the markov LB "
        "certifies; treat the reported gap as indicative only "
        "(docs/formulation/sddp-markov.md §5)");
  }

  // aperture feasibility-cut option sanity.
  if (m_options_.aperture_fcut_sharing
      && !builds_aperture_fcuts(m_options_.aperture_infeasibility))
  {
    SPDLOG_WARN(
        "SDDP: aperture_fcut_sharing is ignored unless "
        "aperture_infeasibility = feasibility_cut or "
        "feasibility_cut_reforward");
  } else if (m_options_.aperture_fcut_sharing
             && m_options_.cut_sharing == CutSharingMode::none
             && m_options_.max_async_spread > 0 && num_scenes > 1)
  {
    SPDLOG_WARN(
        "SDDP: aperture_fcut_sharing is ignored on the async path "
        "(max_async_spread > 0): each scene's aperture feasibility cuts "
        "are installed on that scene only");
  }

  if (m_options_.aperture_infeasibility
      == ApertureInfeasibilityMode::feasibility_cut_reforward)
  {
    if (m_options_.aperture_fcut_reduced_iterations < 0) {
      SPDLOG_WARN(
          "SDDP: aperture_fcut_reduced_iterations = {} < 0 treated as 0 "
          "(full re-forward window from the first iteration)",
          m_options_.aperture_fcut_reduced_iterations);
    }
    SPDLOG_INFO(
        "SDDP: aperture_infeasibility = feasibility_cut_reforward (PLP "
        "fasedual): fact_max_cycles = {}, reduced re-forward window for the "
        "first {} iteration(s)",
        m_options_.fact_max_cycles,
        std::max(0, m_options_.aperture_fcut_reduced_iterations));
  }

  if (m_options_.algorithm_switch_iteration < 0) {
    SPDLOG_WARN(
        "SDDP: algorithm_switch_iteration = {} < 0 treated as 0 (no "
        "algorithm switch)",
        m_options_.algorithm_switch_iteration);
  }

  if (m_options_.aperture_fcut_after_drops < 0) {
    SPDLOG_WARN(
        "SDDP: aperture_fcut_after_drops = {} < 0 treated as 0 "
        "(feasibility cut from an aperture's first infeasibility)",
        m_options_.aperture_fcut_after_drops);
  }

  if (m_options_.aperture_fcut_eps > 0.0) {
    SPDLOG_INFO(
        "SDDP: aperture_fcut_eps = {:.3g}: a feasibility cut that repeats "
        "the previous one of its (scene, phase, aperture) (normalised "
        "distance <= aperture_fcut_repeat_tol = {:.3g}) moves outward by "
        "k*eps*max(1,|rhs|) + |repair distance| on its k-th consecutive "
        "repeat; at most {} cut(s) per aperture, then dropped; LP + trial "
        "state dumped from repeat {}{}",
        m_options_.aperture_fcut_eps,
        m_options_.aperture_fcut_repeat_tol,
        m_options_.aperture_fcut_max_repeats < 0
            ? std::string {"(2 x state variables)"}
            : std::format("{}", m_options_.aperture_fcut_max_repeats),
        m_options_.aperture_fcut_dump_after < 0
            ? std::string {"(state variables / 2 + 1)"}
            : (m_options_.aperture_fcut_dump_after == 0
                   ? std::string {"(never: aperture_fcut_dump_after = 0)"}
                   : std::format("{}", m_options_.aperture_fcut_dump_after)),
        builds_aperture_fcuts(m_options_.aperture_infeasibility)
            ? ""
            : " (inactive: aperture_infeasibility = drop builds no cut)");
  }
  if (m_options_.aperture_drop_tolerance > 0.0) {
    SPDLOG_INFO(
        "SDDP: aperture_drop_tolerance = {:.4f}%: a convergence stop is "
        "accepted while at most this share of the iteration's aperture "
        "solves is infeasible (dropped or cut)",
        100.0 * m_options_.aperture_drop_tolerance);
  }

  // `aperture_drop_weighting`: say up front how cells with dropped
  // apertures will be cut (once per solve).
  const auto& popts = planning_lp().options();
  if (popts.sddp_aperture_drop_floor_alpha_min()) {
    SPDLOG_WARN(
        "SDDP: aperture_drop_floor_alpha_min = true: alpha_min = {} is "
        "charged to EVERY dropped / failed aperture as its cost-to-go "
        "floor, unfolded by the scene probability.  alpha_min bounds the "
        "expected cost-to-go only; the cuts are valid only if alpha_min "
        "<= Q_k(x) for each aperture k and state x",
        popts.sddp_alpha_min().has_value()
            ? std::format("{}", popts.sddp_alpha_min().value_or(0.0))
            : std::string {"unset"});
  }
  if (m_options_.aperture_drop_weighting == ApertureDropWeighting::lower_bound
      && popts.sddp_alpha_floor_mode() != AlphaFloorMode::auto_nonneg
      && !popts.sddp_aperture_drop_floor_alpha_min())
  {
    SPDLOG_INFO(
        "SDDP: aperture_drop_weighting = lower_bound without "
        "alpha_floor_mode = auto: a cell with dropped apertures has no "
        "known per-aperture floor of the cost-to-go and installs no "
        "optimality cut in that iteration");
  } else if (m_options_.aperture_drop_weighting
             == ApertureDropWeighting::renormalise)
  {
    SPDLOG_WARN(
        "SDDP: aperture_drop_weighting = renormalise: expected cuts of "
        "cells with dropped apertures are renormalised over the feasible "
        "apertures and may overestimate the cost-to-go (inflated lower "
        "bound); they are tagged 'rcut' and counted");
  }

  m_scene_phase_states_.resize(num_scenes);
  m_pending_afcuts_.clear();
  m_pending_afcuts_.resize(num_scenes);
  m_afcut_cycles_.clear();
  m_afcut_cycles_.resize(num_scenes);
  m_afcut_reforward_seq_.clear();
  m_afcut_reforward_seq_.resize(num_scenes, 0);
  m_cut_store_.resize_scenes(num_scenes);
  m_infeasibility_counter_.resize(num_scenes);
  m_max_kappa_.resize(num_scenes);
  m_max_kappa_iter_.resize(num_scenes);
  m_iter_max_kappa_.resize(num_scenes);
  m_kappa_enabled_ = planning_lp().options().kappa_enabled();
  // Reset on every solve() — `forward_infeas_rollback` semantics start
  // fresh per call (`SceneRetryState{}` clears the
  // global_cuts_at_last_failure optional).
  m_scene_retry_state_.assign(num_scenes, SceneRetryState {});
  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    m_infeasibility_counter_[scene_index].resize(num_phases, 0);
    m_max_kappa_[scene_index].resize(num_phases, -1.0);
    m_max_kappa_iter_[scene_index].resize(num_phases, IterationIndex {});
    m_iter_max_kappa_[scene_index].resize(num_phases, -1.0);
  }

  // ── Resolve the backward-pass aperture grouping ───────────────────────
  //
  // `aperture_chunk_mode` (per_scene default / per_aperture / chunked) +
  // `aperture_chunk_size` (K for chunked; legacy integer mode selector
  // when the mode is unset) → concrete apertures-per-task K.  See
  // `resolve_aperture_chunk()` for the full table.  The input fields in
  // `m_options_` are left untouched so a cascade re-solve re-resolves
  // from the user values.  A_max uses the per-phase aperture override
  // when present (`PhaseLP::apertures()`), otherwise falls back to the
  // global `simulation.aperture_array` size — matches the runtime
  // resolution in `solve_apertures_for_phase`.
  {
    const auto& global_aps = sim.apertures();
    int max_aps_per_phase = 0;
    for (const auto& plp : sim.phases()) {
      // PhaseLP::apertures() returns a vector<Uid> by reference;
      // empty means "use the global aperture_array", non-empty
      // overrides per phase (and may include duplicates which carry
      // weight semantics).  Either way, the chunk-size budget tracks
      // the count the runtime will actually iterate.
      const auto& per_phase = plp.apertures();
      const int n = !per_phase.empty() ? static_cast<int>(per_phase.size())
                                       : static_cast<int>(global_aps.size());
      max_aps_per_phase = std::max(n, max_aps_per_phase);
    }
    const auto req_mode = m_options_.aperture_chunk_mode;
    const int req_size = m_options_.aperture_chunk_size;
    m_aperture_chunk_ =
        resolve_aperture_chunk(req_mode,
                               req_size,
                               max_aps_per_phase,
                               static_cast<int>(num_scenes),
                               static_cast<int>(physical_concurrency()));
    const auto& rc = m_aperture_chunk_;
    const auto mode_name = enum_name(rc.mode);

    if (rc.legacy_size) {
      SPDLOG_WARN(
          "SDDP Aperture: aperture_chunk_size={} used as a mode selector is "
          "deprecated; set sddp_options.aperture_chunk_mode=\"{}\"{} "
          "(CLI: --aperture-chunk-mode {})",
          req_size,
          mode_name,
          rc.mode == ApertureChunkMode::chunked
              ? std::format(" with aperture_chunk_size={}", req_size)
              : std::string {},
          mode_name);
    }
    if (rc.invalid_size) {
      SPDLOG_WARN(
          "SDDP Aperture: invalid aperture_chunk_size={} (expected K >= 1, "
          "or the legacy -1/0); using {}",
          req_size,
          rc.auto_size ? std::string {"the auto K"}
                       : std::format("aperture_chunk_mode={}", mode_name));
    }
    if (rc.size_ignored) {
      SPDLOG_WARN(
          "SDDP Aperture: aperture_chunk_size={} contradicts "
          "aperture_chunk_mode={} and is ignored ({})",
          req_size,
          mode_name,
          rc.mode == ApertureChunkMode::chunked
              ? "-1 means per_scene; using K = A_max"
              : "K applies only to aperture_chunk_mode=chunked");
    }
    SPDLOG_INFO(
        "SDDP Aperture: chunk_mode={} chunk_size={}{} (A_max={} S={} "
        "cores={})",
        mode_name,
        rc.chunk_size,
        rc.auto_size ? " (auto)" : "",
        max_aps_per_phase,
        num_scenes,
        physical_concurrency());
  }

  // ── Low-memory mode: configure all SystemLPs ──────────────────────────────
  if (m_options_.low_memory_mode != LowMemoryMode::off) {
    const auto codec = select_codec(m_options_.memory_codec);
    // Under a configured process memory limit, also drop the disposable XLP
    // collection wrappers on every `release_backend()` so the resident
    // floor is bounded to the active working set instead of all cells'
    // ~30 MB wrappers (the dominant compress-mode floor on large models).
    // Off when no limit — keeps the P3 keep-resident speed default.
    const bool drop_collections = m_options_.pool_memory_limit_mb > 0.0;
    SPDLOG_INFO("SDDP: low_memory mode {} (codec: {}, checksum: {}){}",
                enum_name(m_options_.low_memory_mode),
                codec_name(codec),
                m_options_.memory_checksum ? "xxh3" : "off",
                drop_collections
                    ? " + drop-collections-on-release (memory limit set)"
                    : "");
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        auto& sys = planning_lp().system(scene_index, phase_index);
        sys.set_low_memory(m_options_.low_memory_mode, codec);
        sys.set_memory_checksum(m_options_.memory_checksum);
        sys.set_drop_collections_on_release(drop_collections);
      }
    }
  }

  // Resolve relative SDDP file paths against `input_directory` (mirrors the
  // aperture-directory resolution at sddp_method.cpp:179-186).  Defined here
  // (ahead of the α-scale block) because the boundary-cut path is needed to
  // derive scale_alpha below; the cut loaders further down reuse the same
  // lambda.  Without this, gtopt invoked from a cwd other than the case dir
  // silently skips boundary / named / hot-start cut files even when the JSON
  // wires them up correctly.  Absolute paths pass through unchanged.  Same
  // rule MonolithicMethod applies to `FutureCost.cuts_file`.
  const auto resolve_input = [&](const std::string& path) -> std::string
  { return resolve_future_cost_path(planning_lp(), path); };

  // ── FutureCost element: the single source of the boundary-cut config ──
  // `apply_future_cost_config` is the same mapping MonolithicMethod uses.
  // The planning layer never copies `sddp_options.boundary_*` into
  // `m_options_` (those legacy keys are translated into the element by
  // `resolve_future_cost_aliases` at planning load), so for a JSON-driven run
  // the element is the only source.  A programmatic `SDDPOptions` with no
  // element (test fixtures) is left untouched.  Applied under
  // `use_user_alpha` too, so the mutual-exclusion check below sees a
  // `cuts_file` authored on the element.
  if (const auto* fc = active_future_cost(planning_lp()); fc != nullptr) {
    apply_future_cost_config(*fc, m_options_);
  }

  // ── Cut audit + splice: verify the boundary-cut file
  // (`integrity_options.cut_verify`) and re-reference it onto this run
  // (`FutureCost.cut_splice`).  Every later reader (phi pre-scan, α scale,
  // loader) sees the prepared file, so they all agree by construction.
  if (!m_options_.boundary_cuts_file.empty()
      && m_options_.boundary_cuts_mode != BoundaryCutsMode::noload
      && !has_active_use_user_alpha(planning_lp()))
  {
    const auto bc_path = resolve_input(m_options_.boundary_cuts_file);
    if (std::filesystem::exists(bc_path)) {
      auto prepared = cuts::prepare_boundary_cuts_file(planning_lp(), bc_path);
      if (!prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
      m_options_.boundary_cuts_file =
          std::filesystem::absolute(*prepared).lexically_normal().string();
    }
  }

  // ── phi_expectation pre-scan (PLP-literal terminal FCF) ────────────────
  // Resolve NVarPhi BEFORE the α-registration pass below: under
  // `BoundaryCutsMode::phi_expectation` the terminal phase carries
  // NVarPhi φ_j columns (one per plane hydrology in the boundary CSV,
  // priced `p_s/NVarPhi`), and `register_alpha_variables` needs the
  // count up front.  The loader later derives the plane→column-rank
  // mapping from the SAME file's sorted distinct `scene` values, so the
  // two sides agree by construction.  Runs AFTER the FutureCost-element
  // consolidation above (the element may author `mode` / `cuts_file`).
  m_boundary_phi_count_ = 0;
  if (m_options_.boundary_cuts_mode == BoundaryCutsMode::phi_expectation
      && !m_options_.boundary_cuts_file.empty())
  {
    // The φ layout replaces the terminal `boundary_cut_sharing` layout;
    // terminal multicut (N scene-keyed varphi columns) is structurally
    // incompatible with the NVarPhi plane-keyed columns — reject rather
    // than silently pick one.
    if (m_options_.boundary_cut_sharing == BoundaryCutSharingMode::multicut) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message =
              "boundary_cuts_mode=phi_expectation is incompatible with "
              "boundary_cut_sharing_mode=multicut: the terminal layout is "
              "the NVarPhi plane-hydrology varphi_j columns, not per-scene "
              "varphi_s.  Use per_scene (default) sharing with "
              "phi_expectation.",
      });
    }
    const auto bc_path = resolve_input(m_options_.boundary_cuts_file);
    if (std::filesystem::exists(bc_path)) {
      m_boundary_phi_count_ = boundary_cut_scene_count(bc_path);
    }
    if (m_boundary_phi_count_ > 0) {
      SPDLOG_INFO(
          "SDDP: boundary_cuts_mode=phi_expectation — NVarPhi={} plane "
          "hydrologies in {}; terminal LPs carry {} varphi_j columns "
          "each priced p_s/NVarPhi (raw per-hydrology cuts)",
          m_boundary_phi_count_,
          bc_path,
          m_boundary_phi_count_);
    } else {
      SPDLOG_WARN(
          "SDDP: boundary_cuts_mode=phi_expectation but no plane "
          "hydrologies could be read from '{}' (missing file or no "
          "`scene` column) — terminal α falls back to the single-column "
          "layout with no boundary cuts",
          bc_path);
    }
  }

  // Auto-scale alpha: tie scale_alpha to the expected α magnitude at
  // master optimum so that the LP-space α coefficient lands O(1)
  // after the cut row's α-pivot equilibration (see
  // ``LinearInterface::add_row`` step 3 + ``SparseRow::pivot_col``).
  //
  // Estimator:
  //   α_phys at convergence ≈ Σ_t z_t = sum of per-phase block
  //   costs at the master's optimal trajectory.  We don't have z_t
  //   pre-solve, but a robust upper-bound proxy is
  //
  //     α_estimate = max_lp_coef × scale_objective × num_phases²
  //
  //   where:
  //     - max_lp_coef = max ``lp_stats_max_abs`` across all cells
  //       (pre-equilibration semantic max; post-equilibration would
  //       be 1.0 — both work as a conservative size proxy)
  //     - scale_objective folds back to physical
  //     - num_phases² is the triangular weight (each later phase's
  //       cost contributes to all earlier α's, so Σ α_t scales as
  //       N(N+1)/2 of the per-phase magnitude)
  //
  // Rounded UP to the next power of 10 (mirrors
  // ``auto_scale_reservoirs``'s ``scale_for()`` helper) so the LP
  // coefficient log shows clean numbers (e.g. ``scale_alpha = 1e9``
  // not ``2.6e9``) — easier to debug and compare across runs.
  //
  // The previous heuristic (`max state var_scale`, e.g. large-case
  // reservoir 1453) tied scale_alpha to the wrong axis: state
  // variables drop out of cut-row LP coefficients (s_v cancels), so
  // their magnitude doesn't drive cut-row κ.  α's magnitude does.
  if (m_options_.scale_alpha <= 0.0) {
    // Boundary-cut workflow: derive scale_alpha from the cut coefficients
    // through the SAME shared computation MonolithicMethod uses
    // (`boundary_cut_scale_alpha`).  The rule no longer depends on any
    // per-method state, so α is scaled identically regardless of solver
    // method.  Only when no boundary-cut file is supplied (cuts are produced
    // dynamically by the backward pass) do we fall back to the α-magnitude
    // proxy below — there are no input coefficients to read in that case.
    double cut_scale = 0.0;
    if (!m_options_.boundary_cuts_file.empty()) {
      const auto bc_path = resolve_input(m_options_.boundary_cuts_file);
      if (std::filesystem::exists(bc_path)) {
        cut_scale = boundary_cut_scale_alpha(
            planning_lp(), bc_path, /*option_scale_alpha=*/0.0);
      }
    }

    if (cut_scale > 0.0) {
      m_options_.scale_alpha = cut_scale;
      SPDLOG_INFO("SDDP: auto scale_alpha = {:.2e} (from boundary-cut coeffs)",
                  m_options_.scale_alpha);
    } else {
      // No input cuts — proxy α's magnitude from the LP coefficient scale.
      //   scale_alpha ≈ scale_obj × num_phases × max_lp_coef
      // Rationale: α_phys at master optimum ≈ Σ_t block_cost_t = O(N)
      // per-phase magnitudes, rounded UP to the next power of ten.
      double max_lp_coef = 1.0;
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
        for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
          const auto& li =
              planning_lp().system(scene_index, phase_index).linear_interface();
          max_lp_coef = std::max(max_lp_coef, li.lp_stats_max_abs());
        }
      }
      const auto scale_obj = planning_lp().options().scale_objective();
      const auto num_phases_d = static_cast<double>(num_phases);
      const auto raw_estimate = max_lp_coef * scale_obj * num_phases_d;
      const auto raw_clamped = std::max(raw_estimate, 1.0);
      m_options_.scale_alpha =
          std::pow(10.0, std::ceil(std::log10(raw_clamped)));
      SPDLOG_INFO(
          "SDDP: auto scale_alpha = {:.2e} (raw_estimate={:.3e} = "
          "max_lp_coef={:.3e} × scale_obj={:.0f} × num_phases={})",
          m_options_.scale_alpha,
          raw_estimate,
          max_lp_coef,
          scale_obj,
          num_phases);
    }
  }

  // The setup steps below (add_col for alpha, get_col bounds for
  // state links, save_base_numrows, cut loading) trigger the
  // reconstruct-from-snapshot transparently per-cell when the backend
  // is released — so no eager build pass is needed here regardless of
  // low_memory mode.

  // `share_cell_scales` (default true): under compress every cell's
  // scale metadata is shared with the other scenes of its phase.  Without
  // it each cell's first reconstruct (just below, for α) materialises a
  // private copy of its column / row scale vectors that outlives the
  // release — `ncols + nrows` doubles per (scene, phase) cell, the bulk
  // of the RSS growth of this step on large cases.
  if (m_options_.share_cell_scales
      && m_options_.low_memory_mode == LowMemoryMode::compress)
  {
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        planning_lp()
            .system(scene_index, phase_index)
            .linear_interface()
            .set_share_cell_scales(/*share=*/true);
        if (auto* ap_sys =
                planning_lp().aperture_system(scene_index, phase_index);
            ap_sys != nullptr)
        {
          ap_sys->linear_interface().set_share_cell_scales(/*share=*/true);
        }
      }
    }
  }

  SPDLOG_INFO("SDDP: adding alpha variables and collecting state links");
  // Per-scene objective-sign scans, folded into the per-phase proof
  // after the setup.  The proof runs in every `alpha_floor_mode`: `auto`
  // uses it for the alpha floor (#947), `lower_bound_mode = best` uses it
  // in every mode to decide whether a master value solved with alpha at
  // the bootstrap pin is a lower bound.
  std::vector<std::vector<uint8_t>> scene_phase_signs(
      static_cast<std::size_t>(num_scenes));
  std::vector<std::string> scene_first_negative(
      static_cast<std::size_t>(num_scenes));
  // Per-scene setup is independent across scenes: each writes to its
  // own slot of m_scene_phase_states_.  Under compress mode every
  // add_col(alpha) / bound-read triggers a snapshot reconstruct per
  // cell via ensure_backend, so a serial loop over 16 scenes × 51
  // phases = ~100s wall on large problems.  Dispatch per-scene to the
  // solver work pool for ~16× speedup on that critical path.
  {
    auto pool = make_solver_work_pool(
        effective_pool_cpu_factor(),
        /*cpu_threshold_override=*/0.0,
        /*scheduler_interval=*/std::chrono::milliseconds(50),
        /*memory_limit_mb=*/m_options_.pool_memory_limit_mb,
        /*pool_label=*/"SDDP alpha-setup pool");
    std::vector<std::future<void>> futures;
    futures.reserve(num_scenes);
    const auto setup_scene =
        [this, num_phases, &scene_phase_signs, &scene_first_negative](
            SceneIndex scene_index)
    {
      // `setup_honours_stop`: a stop request cancels the setup.  Each
      // step below also polls it per cell, so the tasks in flight stop
      // restoring cells from their snapshots at once.
      if (setup_stop_requested()) {
        return;
      }
      initialize_alpha_variables(scene_index);
      if (setup_stop_requested()) {
        return;
      }
      collect_state_variable_links(scene_index);
      if (setup_stop_requested()) {
        return;
      }
      // Objective-sign scan (every `alpha_floor_mode`), one slot per
      // scene (no race).
      scene_phase_signs[to_size(scene_index)] = scan_phase_objective_signs(
          scene_index, scene_first_negative[to_size(scene_index)]);
      // Save per-(scene, phase) base row counts in the same
      // scope so we amortize the ensure_backend rebuilds across
      // all per-cell setup work.
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        auto& li =
            planning_lp().system(scene_index, phase_index).linear_interface();
        li.save_base_numrows();
        m_scene_phase_states_[scene_index][phase_index].base_nrows =
            li.base_numrows();
      }
      SPDLOG_DEBUG("SDDP: scene {} initialized ({} state links)",
                   uid_of(scene_index),
                   m_scene_phase_states_[scene_index].empty()
                       ? 0
                       : m_scene_phase_states_[scene_index][first_phase_index()]
                             .outgoing_links.size());
    };
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      // Inline fallback on refusal: silently skipping a scene's
      // α/state-link setup would corrupt the whole solve.
      futures.push_back(submit_or_run_inline(
          *pool, [setup_scene, scene_index] { setup_scene(scene_index); }));
    }
    // Join ALL setup tasks before the first failure propagates.
    get_all_futures(futures);
  }

  // A stop request during the setup: the cells left are not set up, so
  // end here — nothing was solved and there are no cuts to save.  The
  // caller exits as stopped before the solve (no simulation pass, no
  // solution output).  `setup_honours_stop = false` keeps the previous
  // behaviour (the whole setup, then iteration 0 sees the stop and the
  // simulation pass and the output run).
  if (setup_stop_requested()) {
    SPDLOG_WARN(
        "SDDP: stop requested during the alpha / state-link setup: "
        "ending the run before the first iteration (nothing solved, no "
        "cuts to save)");
    return std::unexpected(Error {
        .code = ErrorCode::Cancelled,
        .message = "SDDP: stop requested during the alpha / state-link setup",
    });
  }

  // Before any cut is installed (hot start, boundary): the α floor reads it.
  prove_future_cost_nonnegative(scene_phase_signs, scene_first_negative);

  // ── Exchangeability of the scenes (one_phi / exchangeable) ────────────────
  //
  // `exchangeability_check = input` (default): the groups come from the
  // input data, `Scene.exchange_group`, written (or verified) by
  // `check_scene_exchangeability_input` before the LP build.  `full` /
  // `sample`: the start-up LP check below.  `both`: the two, a scene pair
  // shares cuts only when both put it in one group.  Without groups on
  // the scenes (the SDDP method run without `gtopt_main`), `input` falls
  // back to the LP check `full`.
  const auto exchange_mode = m_options_.exchangeability_check;
  const auto input_groups = [this] -> std::optional<std::vector<int>>
  {
    const auto& scenes = planning_lp().simulation().scenes();
    std::vector<int> labels;
    labels.reserve(scenes.size());
    for (const auto& scene : scenes) {
      if (!scene.scene().exchange_group.has_value()) {
        return std::nullopt;
      }
      labels.push_back(*scene.scene().exchange_group);
    }
    return normalize_exchange_groups(labels);
  }();
  const bool use_input_groups = runs_input_exchangeability_check(exchange_mode)
      && input_groups.has_value();
  const bool run_lp_check = exchange_mode == ExchangeabilityCheck::full
      || exchange_mode == ExchangeabilityCheck::sample
      || exchange_mode == ExchangeabilityCheck::both
      || (exchange_mode == ExchangeabilityCheck::input && !use_input_groups);
  const auto lp_check_mode = exchange_mode == ExchangeabilityCheck::sample
      ? ExchangeabilityCheck::sample
      : ExchangeabilityCheck::full;
  const auto format_groups = [](const std::vector<int>& group)
  {
    std::string out;
    for (const int g : group) {
      out += std::format("{}{}", out.empty() ? "" : " ", g);
    }
    return out;
  };
  const auto count_groups = [](const std::vector<int>& group)
  { return group.empty() ? 0 : 1 + *std::ranges::max_element(group); };
  const bool sharing_mode =
      (m_options_.cut_sharing == CutSharingMode::one_phi
       || m_options_.cut_sharing == CutSharingMode::exchangeable)
      && planning_lp().simulation().scene_count() > 1;
  if (sharing_mode && exchange_mode == ExchangeabilityCheck::input
      && !use_input_groups)
  {
    SPDLOG_INFO(
        "SDDP: exchangeability_check = input: the scenes carry no "
        "exchange_group (the input check did not run), so the start-up LP "
        "check (full) is used instead");
  }

  // Start-up LP exchangeability check: parallel per phase, polls the
  // stop request, logs its progress and cost.
  const auto run_exchangeability_check = [this, lp_check_mode]
  {
    ExchangeabilityCheckOptions check;
    check.max_probe_entries = 5'000'000;
    check.aperture_cache = &m_aperture_cache_;
    check.mode = lp_check_mode;
    check.pool_cpu_factor = effective_pool_cpu_factor();
    check.pool_memory_limit_mb = m_options_.pool_memory_limit_mb;
    // Polled per (phase, scene).  `setup_honours_stop = false` keeps
    // the setup running to the end, as for the α setup.
    check.stop_requested = [this] { return setup_stop_requested(); };
    SPDLOG_INFO(
        "SDDP: exchangeability LP check ({}) of {} scene(s) x {} phase(s) ...",
        enum_name(lp_check_mode),
        planning_lp().simulation().scene_count(),
        planning_lp().simulation().phase_count());
    auto result = SddpCutOracle::check_scene_exchangeability(
        planning_lp(), m_options_, check);
    SPDLOG_INFO(
        "SDDP: exchangeability LP check ({}) {} in {:.2f} s ({} scene x phase "
        "x aperture comparisons)",
        enum_name(lp_check_mode),
        result.stopped ? "stopped on request" : "done",
        result.seconds,
        result.comparisons);
    return result;
  };
  // A stop during the check: with `setup_honours_stop` (default) the run
  // ends here, as a stop during the α setup does.
  const auto exchangeability_stopped = []
  {
    SPDLOG_WARN(
        "SDDP: stop requested during the exchangeability check: ending the "
        "run before the first iteration (nothing solved, no cuts to save)");
    return std::unexpected(Error {
        .code = ErrorCode::Cancelled,
        .message = "SDDP: stop requested during the exchangeability check",
    });
  };
  // ── cut_sharing = one_phi: the scenes must share the same future ──────────
  //
  // A scene's cut is installed on every other scene's α (PLP "one phi").
  // That is valid only when the cost-to-go functions coincide up to the
  // scene probability: the same LPs from the next phase on once a common
  // backward aperture is applied.  Compared here on the LPs as built
  // (bounds, right-hand sides, coefficients and costs in physical units).
  if (m_options_.cut_sharing == CutSharingMode::one_phi
      && planning_lp().simulation().scene_count() > 1)
  {
    const bool allow = m_options_.one_phi_allow_unexchangeable;
    if (!aperture_cuts_effective()) {
      constexpr std::string_view msg =
          "SDDP: cut_sharing_mode = one_phi needs backward apertures: "
          "without them each scene's cuts describe its own sample path and "
          "are not valid for the other scenes.  Use cut_sharing_mode = "
          "none, or define apertures";
      if (!allow) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::string {msg},
        });
      }
      SPDLOG_WARN("{} (continuing: one_phi_allow_unexchangeable)", msg);
    }
    if (exchange_mode == ExchangeabilityCheck::off) {
      SPDLOG_WARN(
          "SDDP: cut_sharing_mode = one_phi with exchangeability_check = off: "
          "the scenes are assumed to share the same future (not checked); "
          "if they do not, the shared cuts are invalid");
    }
    if (use_input_groups) {
      if (count_groups(*input_groups) > 1) {
        const auto msg = std::format(
            "SDDP: cut_sharing_mode = one_phi refused: the input check puts "
            "the scenes in {} exchange groups (group of each scene: {}); "
            "see the validation report for the field, scene and phase that "
            "differ.  Use cut_sharing_mode = exchangeable or multicut",
            count_groups(*input_groups),
            format_groups(*input_groups));
        if (!allow) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message = msg,
          });
        }
        SPDLOG_WARN("{}\n(continuing: one_phi_allow_unexchangeable)", msg);
      } else {
        SPDLOG_INFO(
            "SDDP: cut_sharing=one_phi: the input check found the scenes "
            "exchangeable (one group: same scenario data from phase 1 on "
            "wherever no aperture overwrites it, same boundary cuts)");
      }
    }
    if (run_lp_check) {
      const auto exchange = run_exchangeability_check();
      if (exchange.stopped) {
        return exchangeability_stopped();
      }
      if (!exchange.exchangeable) {
        std::string details;
        for (const auto& line : exchange.differences) {
          details += "\n  " + line;
        }
        const auto msg = std::format(
            "SDDP: cut_sharing_mode = one_phi refused: the scenes do not "
            "share the same future (a cut of one scene would not be valid "
            "for another).  First differences, with each backward "
            "aperture of each phase applied:{}",
            details);
        if (!allow) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message = msg,
          });
        }
        SPDLOG_WARN("{}\n(continuing: one_phi_allow_unexchangeable)", msg);
      }
      if (exchange.exchangeable && exchange.matrix_checked) {
        SPDLOG_INFO(
            "SDDP: cut_sharing=one_phi: the scenes share the same future "
            "(bounds, right-hand sides, coefficients and costs compared with "
            "{} backward aperture of each phase applied)",
            lp_check_mode == ExchangeabilityCheck::sample
                ? "a sample (first / middle / last)"
                : "each");
      } else if (exchange.exchangeable) {
        SPDLOG_WARN(
            "SDDP: cut_sharing=one_phi: bounds, right-hand sides and costs "
            "of the scenes agree, but the LPs are too large to compare "
            "their coefficients entry by entry: scenario-dependent "
            "coefficients (e.g. a profile on an expansion variable) would "
            "go unnoticed.  Run cut_audit_oracle = sample to check the "
            "shared cuts");
      }
    }
    if (!use_input_groups && !m_options_.boundary_cuts_file.empty()
        && m_options_.boundary_cuts_mode != BoundaryCutsMode::noload)
    {
      SPDLOG_WARN(
          "SDDP: cut_sharing=one_phi: the terminal boundary cuts are loaded "
          "after this check and are not compared; the shared cuts are valid "
          "only if every scene gets the same terminal future cost (up to "
          "its probability)");
    }
    if (const auto& system =
            planning_lp()
                .system(first_scene_index(), first_phase_index())
                .system();
        !system.reservoir_production_factor_array.empty()
        || !system.reservoir_seepage_array.empty()
        || !system.reservoir_discharge_limit_array.empty())
    {
      SPDLOG_WARN(
          "SDDP: cut_sharing=one_phi: volume-dependent coefficients "
          "(production factor, seepage, discharge limit) are re-linearised "
          "at each scene's own trial state, so the shared cuts are exact "
          "only for the scene that built them");
    }
  }

  // ── cut_sharing = exchangeable: share inside proven groups only ──────────
  m_options_.scene_share_groups.clear();
  if (m_options_.cut_sharing == CutSharingMode::exchangeable
      && planning_lp().simulation().scene_count() > 1)
  {
    if (exchange_mode == ExchangeabilityCheck::off) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = "SDDP: cut_sharing_mode = exchangeable needs the "
                     "exchangeability check to form its groups: use "
                     "exchangeability_check = input, full, sample or both",
      });
    }
    std::vector<int> group;
    std::string source;
    if (use_input_groups) {
      group = *input_groups;
      source = "input check";
    }
    bool matrix_checked = true;
    if (run_lp_check) {
      const auto exchange = run_exchangeability_check();
      if (exchange.stopped) {
        return exchangeability_stopped();
      }
      matrix_checked = exchange.matrix_checked;
      group = group.empty() ? exchange.group
                            : intersect_exchange_groups(group, exchange.group);
      source = source.empty() ? "LP check" : "input and LP checks";
    }
    m_options_.scene_share_groups = group;
    SPDLOG_INFO(
        "SDDP: cut_sharing=exchangeable: {} scene(s) in {} group(s) sharing "
        "cuts ({}; group of each scene: {}){}",
        group.size(),
        count_groups(group),
        source,
        format_groups(group),
        matrix_checked
            ? ""
            : "; LPs too large to compare coefficients entry by entry: "
              "bounds, right-hand sides and costs only");
  }

  // ── Load hot-start cuts and track max iteration for offset ────────────────
  // Recovery cuts (explicit input, scene recovery) require
  // recovery_mode >= cuts.  Without --recover, the solver starts cold.
  // All individual load events are logged at DEBUG; one summary INFO line
  // is emitted at the end so a user can tell cold-vs-warm at a glance.
  m_iteration_offset_ = IterationIndex {};

  std::size_t cuts_count = 0;
  std::string cuts_source;  // "" → cold; otherwise file or dir path
  // Why a REQUESTED hot start ended cold (empty when no hot start was
  // requested, or when it loaded ≥ 1 cut).  Surfaced at WARN in the
  // summary line below — a silent "cuts=cold" after the user pointed
  // `cuts_input_file` at a cut file cost a full study run to diagnose.
  std::string cold_reason;
  std::size_t boundary_count = 0;
  // Boundary-cut gap diagnostics state (re-derived on every initialize).
  m_boundary_cuts_loaded_ = false;
  m_scene_alpha_restitution_.assign(
      static_cast<std::size_t>(planning_lp().simulation().scene_count()), 0.0);

  // `resolve_input` is defined above the α-scale block (it is also used to
  // locate the boundary-cut file for scale_alpha).

  if (m_options_.recovery_mode >= RecoveryMode::cuts) {
    if (!m_options_.cuts_input_file.empty()) {
      auto cuts_path = resolve_input(m_options_.cuts_input_file);
      // Certified / manifest-carrying hot-start files:
      // verify, splice per phase and convert to the internal layout.  An
      // internal file without a manifest comes back unchanged.
      if (std::filesystem::exists(cuts_path)) {
        auto prepared =
            cuts::prepare_hot_start_cuts_file(planning_lp(), cuts_path);
        if (!prepared) {
          return std::unexpected(std::move(prepared.error()));
        }
        cuts_path = std::move(*prepared);
      }
      auto result = load_cuts(cuts_path);
      if (result.has_value()) {
        // load_cuts() already updated m_iteration_offset_ via next() so
        // the first new iteration is strictly past result->max_iteration.
        cuts_count = result->count;
        cuts_source = cuts_path;
        SPDLOG_DEBUG("SDDP hot-start: loaded {} cuts (max_iter={})",
                     result->count,
                     result->max_iteration);
        if (result->count == 0) {
          cold_reason = std::format(
              "cuts_input_file '{}' contains no loadable cut (empty file, "
              "or no row matched a (scene, phase) of this case)",
              cuts_path);
        }
      } else {
        cold_reason = std::format("could not load cuts_input_file '{}': {}",
                                  cuts_path,
                                  result.error().message);
      }
    } else if (m_options_.cut_recovery_mode != HotStartMode::none
               && (!m_options_.cuts_output_file.empty()
                   || !m_options_.hot_start_cut_directory.empty()))
    {
      const auto cut_dir = m_options_.hot_start_cut_directory.empty()
          ? std::filesystem::path(m_options_.cuts_output_file).parent_path()
          : std::filesystem::path(m_options_.hot_start_cut_directory);
      if (!cut_dir.empty() && std::filesystem::exists(cut_dir)) {
        auto result = load_scene_cuts_from_directory(cut_dir.string());
        if (result.has_value() && result->count > 0) {
          // Start strictly past the highest loaded iteration; otherwise
          // the first new save_cuts_for_iteration would collide with a
          // loaded cut at the same index in m_cut_store_.
          m_iteration_offset_ =
              std::max(m_iteration_offset_, next(result->max_iteration));
          cuts_count = result->count;
          cuts_source = cut_dir.string();
          SPDLOG_DEBUG("SDDP hot-start: loaded {} cuts from {} (max_iter={})",
                       result->count,
                       cut_dir.string(),
                       result->max_iteration);
        } else {
          cold_reason = result.has_value()
              ? std::format("no cut found in directory '{}'", cut_dir.string())
              : std::format("could not load cuts from '{}': {}",
                            cut_dir.string(),
                            result.error().message);
        }
      } else {
        cold_reason = std::format(
            "cut directory '{}' (from cuts_output_file) does not exist",
            cut_dir.string());
      }
    }
  } else if (!m_options_.cuts_input_file.empty()) {
    // The CLI forces recovery_mode=none unless `--recover` is passed, so
    // a cuts_input_file set via JSON / `--set` alone is ignored.
    cold_reason = std::format(
        "cuts_input_file '{}' ignored because recovery_mode={} (pass "
        "--recover to load it)",
        m_options_.cuts_input_file,
        enum_name(m_options_.recovery_mode));
  }

  // ── Apply caller-supplied offset hint (e.g. cascade level base) ───────
  // Composed with the hot-start offset via std::max, so hot-start cuts
  // always win when they demand a higher offset.  This is what gives
  // each cascade level a disjoint iteration-index range in m_cut_store_
  // without relying on inherited cuts to carry the offset forward.
  if (const auto hint = m_options_.iteration_offset_hint; hint.has_value()) {
    m_iteration_offset_ = std::max(m_iteration_offset_, *hint);
  }

  // ── User-overridable FCF (piece 5 step 2a) ────────────────────────────
  // When an active FutureCost element carries `use_user_alpha`, the modeller's
  // global `state`/`link` α DecisionVariable + global UserConstraint cut row(s)
  // replace the built-in boundary-cut FCF.  The built-in α was already
  // registered INERT (cost 0, not a state var) in `initialize_alpha_variables`.
  // Here we (1) reject the both-active combination, (2) check the user α exists
  // and is priced, (3) skip the boundary-cut load entirely (the user's
  // UserConstraint cuts already built the recourse during the LP-build pass).
  if (const auto* fc = active_future_cost(planning_lp());
      fc != nullptr && fc->use_user_alpha.value_or(false))
  {
    // (1) Mutual exclusion vs the built-in boundary-cut FCF.
    if (!m_options_.boundary_cuts_file.empty()) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': use_user_alpha and cuts_file are "
              "mutually exclusive — the user-authored α + cuts replace the "
              "boundary-cut FCF, so supplying both is ambiguous",
              fc->name),
      });
    }

    // (2) The user α DecisionVariable must exist AND be priced (cost != 0):
    //     a zero-cost α is never minimised, so the FCF has no objective weight
    //     and the master is effectively unbounded below in the future-cost
    //     dimension.  `user_alpha_uid` is REQUIRED.
    const auto ua_uid = fc->user_alpha_uid;
    if (!ua_uid.has_value()) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': use_user_alpha requires user_alpha_uid (the "
              "uid of the global state/link α DecisionVariable)",
              fc->name),
      });
    }
    // Read the user α DecisionVariable's cost from the System INPUT data (not
    // the LP collection, which compress mode drops for planning-only elements).
    double user_alpha_cost = 0.0;
    bool found_user_alpha = false;
    {
      const auto& sys0 =
          planning_lp().system(SceneIndex {0}, PhaseIndex {0}).system();
      for (const auto& dv : sys0.decision_variable_array) {
        if (dv.uid == *ua_uid) {
          found_user_alpha = true;
          user_alpha_cost = dv.cost.value_or(0.0);
          break;
        }
      }
    }
    if (!found_user_alpha) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': user_alpha_uid={} does not match any "
              "DecisionVariable",
              fc->name,
              static_cast<std::uint64_t>(*ua_uid)),
      });
    }
    if (user_alpha_cost == 0.0) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': the user α DecisionVariable (uid={}) has "
              "cost == 0 — an unpriced cost-to-go leaves the master unbounded "
              "below in the future-cost dimension; set a positive cost (1.0 "
              "for the canonical 1:1 FCF weight)",
              fc->name,
              static_cast<std::uint64_t>(*ua_uid)),
      });
    }

    // (3) `use_user_alpha && multicut` is rejected (piece 5 step 2c, increment
    //     A scope).  The user α is a SINGLE column priced `cost`, whereas
    //     `CutSharingMode::multicut` expects N dedicated `varphi_s` α columns
    //     (one per source scene) to route per-scenario cuts onto.  The
    //     user-α backward dispatch puts every scene's cut on the same single
    //     user-α column, so multicut routing has no `varphi_s` to target.
    //     Multicut support over a user α is DEFERRED (increment D).
    //     `markov` has the same single-vs-many-column incompatibility (its
    //     M state columns `varphi_m` carry the theorem-MK1 pricing) and is
    //     rejected for the same reason.
    if (m_options_.cut_sharing == CutSharingMode::multicut
        || m_options_.cut_sharing == CutSharingMode::markov)
    {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "FutureCost '{}': use_user_alpha is incompatible with "
              "cut_sharing={} — the user α is a single column, not the "
              "mode's per-scene/per-state varphi columns.  Use "
              "cut_sharing=none (multicut/markov support over a user α is "
              "deferred)",
              fc->name,
              enum_name(m_options_.cut_sharing)),
      });
    }

    // (4) `use_user_alpha && mean_shift` → mean_shift is meaningless (no
    //     boundary cuts to rebase); warn it is ignored.
    if (fc->mean_shift.value_or(false) || m_options_.boundary_cuts_mean_shift) {
      SPDLOG_WARN(
          "FutureCost '{}': mean_shift is ignored under use_user_alpha (there "
          "are no boundary cuts to rebase)",
          fc->name);
    }

    SPDLOG_INFO(
        "SDDP: use_user_alpha active (FutureCost '{}', user α uid={}, cost={}) "
        "— skipping boundary-cut load; built-in α is inert",
        fc->name,
        static_cast<std::uint64_t>(*ua_uid),
        user_alpha_cost);
    // m_scene_alpha_offsets_ stays zero (no rebase under user α).
  } else if (!m_options_.boundary_cuts_file.empty()) {
    // ── Load boundary cuts (future-cost function for last phase) ──────────
    // Boundary cuts are part of the problem specification (analogous to
    // PLP's "planos de embalse"), NOT recovery state.  They do NOT
    // affect the iteration offset — the solver always starts from
    // iteration 0 (or from the recovery offset if recovery cuts exist).
    // Missing file with a non-empty config path = WARN (silent skip used
    // to mask common "cwd ≠ case dir" mistakes).
    const auto bc_path = resolve_input(m_options_.boundary_cuts_file);
    if (std::filesystem::exists(bc_path)) {
      auto result = load_boundary_cuts(bc_path);
      if (result.has_value()) {
        boundary_count = result->count;
        // Capture the per-scene α-rebase offsets c̄ (zero unless the
        // mean-shift opt-in fired and the scene received cuts).  The
        // accessor `scene_alpha_offset()` keeps exposing the raw c̄ for
        // tests and for `populate_future_cost_output`.
        m_scene_alpha_offsets_ = std::move(result->alpha_offsets_per_scene);

        // ── α-rebase restitution: fold c̄ into the LP objective ──────────
        // The mean-shift substitution α' = α − c̄ (applied to the last-phase
        // boundary cuts in `load_boundary_cuts_csv`) lowers the reported
        // objective by c̄.  Fold c̄ back via `add_obj_constant` so it reaches
        // the solver's NATIVE objective offset — the unified treatment shared
        // with the monolithic path (`source/monolithic_method.cpp`), replacing
        // the former per-display add-backs (removed in sddp_method_iteration /
        // sddp_iteration).
        //
        // Why the FIRST phase (not the last, where the cuts live): SDDP is
        // decomposed per (scene, phase).  The reported LB is the first-phase
        // master's `get_obj_value()`, and the reported UB is the α-stripped
        // forward-pass sum `Σ_p (obj_p − α_p)` — which picks up an additive
        // constant only through phase 0's `get_obj_value()` (the sum strips α,
        // not the constant).  Folding c̄ into phase 0 restores BOTH bounds by
        // exactly c̄; a last-phase fold would leave the master LB short by c̄
        // and break `on_lb ≈ on_ub`.  The argmin is unchanged, so cuts / trial
        // values / convergence stay byte-identical — only the reported
        // objective now carries c̄.
        const auto master_phase = first_phase_index();
        // Restitution factor = Σ (terminal α column weights) — the actual
        // objective drop caused by shifting every terminal cut by c̄:
        //   * single-α / multicut (non-phi): Σ = 1.0 → fold back c̄.
        //   * phi_expectation: NVarPhi φ_j columns priced `p_s/NVarPhi`,
        //     so Σ = p_s → fold back `p_s·c̄`.  Folding the full c̄ here
        //     would overshoot by (1−p_s)·c̄ per scene (large: 17/18·c̄ at
        //     18 uniform scenes) and desync the LB/UB from the true
        //     `p_s·Φ̂`.  See terminal_fcf_math.md §Q4 and the mean-shift
        //     comment in `load_boundary_cuts_csv`.
        const bool phi_terminal =
            m_options_.boundary_cuts_mode == BoundaryCutsMode::phi_expectation
            && m_boundary_phi_count_ > 0;
        const auto scene_masses = phi_terminal
            ? scene_probability_masses(planning_lp().simulation())
            : std::vector<double> {};
        double mass_total = 0.0;
        for (const double m : scene_masses) {
          mass_total += m;
        }
        for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
          const double c_bar = scene_alpha_offset(scene_index);
          if (c_bar == 0.0) {
            continue;
          }
          double restitution = c_bar;
          if (phi_terminal && mass_total > 0.0) {
            const auto si = to_size(scene_index);
            const double own =
                si < scene_masses.size() ? scene_masses[si] : 0.0;
            // p_s = own / mass_total.  A zero-probability scene (own == 0)
            // carries no terminal α weight, so the mean-shift never moved its
            // objective and its restitution is exactly 0 — which own/mass_total
            // yields directly.  The outer `mass_total > 0.0` guard keeps the
            // division safe.
            restitution = (own / mass_total) * c_bar;
          }
          planning_lp()
              .system(scene_index, master_phase)
              .linear_interface()
              .add_obj_constant(restitution);
          m_scene_alpha_restitution_[scene_index] = restitution;
        }
        m_boundary_cuts_loaded_ = result->count > 0;

        SPDLOG_INFO("SDDP: loaded {} boundary cuts from FutureCost '{}' ({})",
                    result->count,
                    m_options_.boundary_cuts_file,
                    bc_path);
      } else {
        // A FutureCost the case names but that cannot be read is an
        // error by default: running on with α pinned at 0 silently drops
        // the future-cost function (`input_options.missing_cuts_file`).
        const auto msg = std::format(
            "FutureCost cuts_file '{}' ({}) could not be loaded: {}",
            m_options_.boundary_cuts_file,
            bc_path,
            result.error().message);
        if (planning_lp()
                .options()
                .input_options()
                .effective_missing_cuts_file()
            == MissingCutsFilePolicy::error)
        {
          return std::unexpected(Error {
              .code = ErrorCode::FileIOError,
              .message = std::format(
                  "{} (set options.input_options.missing_cuts_file = "
                  "\"warn\" to run without a future-cost function)",
                  msg),
          });
        }
        SPDLOG_WARN("SDDP: {} — α at the last phase stays pinned at 0", msg);
      }
    } else {
      const auto msg =
          std::format("FutureCost cuts_file '{}' not found (resolved to '{}')",
                      m_options_.boundary_cuts_file,
                      bc_path);
      if (planning_lp().options().input_options().effective_missing_cuts_file()
          == MissingCutsFilePolicy::error)
      {
        return std::unexpected(Error {
            .code = ErrorCode::FileIOError,
            .message = std::format(
                "{}: a missing future-cost function changes every result "
                "(fix the path, which is relative to input_directory; set "
                "boundary_cuts_mode = \"noload\" on the FutureCost, or "
                "options.input_options.missing_cuts_file = \"warn\")",
                msg),
        });
      }
      SPDLOG_WARN("SDDP: {} — α at the last phase will stay pinned at 0", msg);
    }
  }

  // FutureCost α-output is enabled at the END of solve() by
  // populate_future_cost_output(), which publishes the per-scene rebase
  // offsets onto the persistent SimulationLP.  FutureCostLP::add_to_output
  // then SELF-FINDS its α columns + rebase at write time, so the output works
  // under ALL low_memory modes.

  // ── One-line hot-start summary so cold-vs-warm is visible at a glance ──
  // The "named" hot-start path was retired in 2026-05; internal cuts
  // travel via the Parquet ``cuts_input_file`` route only.  Boundary
  // cuts (CSV) are still loaded above when ``boundary_cuts_file`` is
  // set.
  {
    const auto fmt_count = [](std::size_t n) -> std::string
    { return n == 0 ? std::string {"none"} : std::to_string(n); };
    const auto cuts_str = (cuts_source.empty() || cuts_count == 0)
        ? std::string {"cold"}
        : fmt_count(cuts_count);
    if (cold_reason.empty()) {
      SPDLOG_INFO("SDDP HotStart: cuts={} boundary={} iter_offset={}",
                  cuts_str,
                  fmt_count(boundary_count),
                  m_iteration_offset_);
    } else {
      SPDLOG_WARN(
          "SDDP HotStart: cuts={} boundary={} iter_offset={} — requested "
          "hot start NOT applied: {}",
          cuts_str,
          fmt_count(boundary_count),
          m_iteration_offset_,
          cold_reason);
    }
  }

  // ── Low-memory: release every per-cell backend after initialization ─────
  //
  // `release_backend` is a no-op under `LowMemoryMode::off`, so the loop
  // runs unconditionally.  Cut loaders already populated `m_active_cuts_`
  // via `record_cut_row`, so the persistent state needed to reconstruct
  // each cell is intact.  Eager release here keeps the memory profile
  // uniform under compress: the forward pass's per-phase
  // `ensure_lp_built` will reload each cell on first touch.
  //
  // Under `compress` each release does real work (zstd/lz4 compression
  // of a multi-MB flat LP).  For 800+ cells that's seconds of CPU.
  // Dispatch across the solver work pool when more than one cell is
  // in the grid; otherwise fall through to a direct call.
  if (m_options_.low_memory_mode != LowMemoryMode::off
      && num_scenes * num_phases > 1)
  {
    auto pool = make_solver_work_pool(
        effective_pool_cpu_factor(),
        /*cpu_threshold_override=*/0.0,
        /*scheduler_interval=*/std::chrono::milliseconds(50),
        /*memory_limit_mb=*/m_options_.pool_memory_limit_mb,
        /*pool_label=*/"SDDP backend-release pool");
    std::vector<std::future<void>> futures;
    futures.reserve(static_cast<std::size_t>(num_scenes)
                    * static_cast<std::size_t>(num_phases));
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        futures.push_back(submit_or_run_inline(
            *pool,
            [this, scene_index, phase_index]
            {
              auto& sys = planning_lp().system(scene_index, phase_index);
              sys.release_backend();
              // `share_cell_scales`: share the scale vectors with the
              // sibling scenes again (no-op when off).
              sys.linear_interface().park_released_cell();
            }));
      }
    }
    // Join ALL release tasks before the first failure propagates.
    get_all_futures(futures);
  } else {
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
        auto& sys = planning_lp().system(scene_index, phase_index);
        sys.release_backend();
        sys.linear_interface().park_released_cell();
      }
    }
  }

  // ── Build preallocated iteration vector ───────────────────────────────────
  {
    // `next(offset, n)` returns the exclusive upper bound of a training
    // run starting at `m_iteration_offset_` and taking `max_iterations`
    // steps — the strong-index analogue of `offset + n` kept strongly
    // typed so the iota_range and array subscripts below don't need
    // any cast back from `Index`.
    const auto total_iterations =
        next(m_iteration_offset_, m_options_.max_iterations);
    m_iterations_.resize(total_iterations);
    for (const auto iidx :
         iota_range<IterationIndex>(IterationIndex {0}, total_iterations))
    {
      m_iterations_[iidx] = IterationLP {
          Iteration {
              .index = value_of(iidx),
          },
          iidx,
      };
    }
    // Overlay user-specified entries from simulation.iteration_array
    for (const auto& iter : sim.simulation().iteration_array) {
      const auto idx = IterationIndex {iter.index};
      if (iter.index >= 0 && iter.index < total_iterations) {
        m_iterations_[idx] = IterationLP {
            iter,
            idx,
        };
      }
    }
    SPDLOG_DEBUG("SDDP: preallocated {} iteration entries ({} user-specified)",
                 total_iterations,
                 sim.simulation().iteration_array.size());
  }

  m_initialized_ = true;

  const auto init_s = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - init_start)
                          .count();
  SPDLOG_INFO("SDDP: initialization complete ({:.2f}s)", init_s);
  return {};
}

void SDDPMethod::reset_live_state() noexcept
{
  // Publish a fresh default-initialised snapshot.  Callers of the
  // live-query API see `(iteration=0, gap=1.0, lb=0.0, ub=0.0,
  // converged=false)` as a single coherent reset.
  publish_live_metrics_(LiveMetrics {});
  m_current_pass_.store(SDDPPass::idle);
  m_scenes_done_.store(0);
}

auto SDDPPlanningMethod::solve(PlanningLP& planning_lp,
                               const SolverOptions& opts)
    -> std::expected<int, Error>
{
  const auto num_scenes = static_cast<int>(planning_lp.systems().size());
  const auto num_phases = num_scenes > 0
      ? static_cast<int>(planning_lp.systems().front().size())
      : 0;
  SPDLOG_INFO(
      "SDDPMethod: starting {} scene(s) × {} phase(s)", num_scenes, num_phases);

  SDDPMethod sddp(planning_lp, m_sddp_opts_);
  auto results = sddp.solve(opts);

  if (!results.has_value()) {
    return std::unexpected(std::move(results.error()));
  }

  m_last_results_ = std::move(*results);

  // Populate the SDDP summary on planning_lp for write_out() consumption.
  if (!m_last_results_.empty()) {
    const auto& last = m_last_results_.back();
    // Count only training iterations (all but the final simulation pass).
    const auto n = static_cast<int>(m_last_results_.size());
    const int training_iters = n > 1 ? n - 1 : n;
    const auto apertures = sddp.aperture_drop_tracker().summary();
    planning_lp.set_sddp_summary({
        .gap = last.gap,
        .gap_change = last.gap_change,
        .lower_bound = last.lower_bound,
        .upper_bound = last.upper_bound,
        .max_kappa = sddp.global_max_kappa(),
        .iterations = training_iters,
        .converged = last.converged,
        .stationary_converged = last.stationary_converged,
        .statistical_converged = last.statistical_converged,
        .aperture_solves = apertures.solves,
        .aperture_infeasible = apertures.infeasible,
        .aperture_failed = apertures.failed,
        .aperture_dropped_last_iteration = apertures.dropped_in_last_iteration,
        .aperture_fcuts = apertures.fcuts,
        .aperture_fcut_fallbacks = apertures.fcut_fallbacks,
        .aperture_renormalised_cuts = apertures.renormalised_cuts,
    });
  }

  // Return 0 on success.
  // Reaching max_iterations without convergence is still a valid result:
  // the simulation pass already produced a final forward-pass solution,
  // so we return success to allow write_out() and exit(0).
  if (!m_last_results_.empty()) {
    const auto& last = m_last_results_.back();
    if (last.converged) {
      SPDLOG_INFO("SDDP: converged (gap={:.2f}%)", 100.0 * last.gap);
    } else {
      // Name the criterion that was live and its value so the operator
      // sees WHY the run did not stop.  Only one criterion is active:
      // bound stationarity when enabled, else the primary gap test.
      if (m_sddp_opts_.stationarity_enabled()) {
        SPDLOG_WARN(
            "SDDP: max_iterations reached without convergence "
            "(stationary_bound={}: ΔUB={:.3e}, ΔLB={:.3e}, "
            "Δbest_UB={:.3e} vs "
            "stationary_tol={:.3e} over stationary_window={}; gap={:.3e} "
            "is not a stop criterion while stationarity is enabled — set "
            "stationary_tol=0 to stop on convergence_tol), returning best "
            "solution",
            enum_name(m_sddp_opts_.stationary_bound),
            last.gap_change,
            last.lb_change,
            last.ub_best_change,
            m_sddp_opts_.stationary_tol,
            m_sddp_opts_.stationary_window,
            last.gap);
      } else {
        SPDLOG_WARN(
            "SDDP: max_iterations reached without convergence "
            "(gap={:.3e} not in (-{:.0e}, convergence_tol={:.3e}); "
            "bound stationarity disabled), returning best solution",
            last.gap,
            kSddpGapFpEpsilon,
            m_sddp_opts_.convergence_tol);
      }
    }
    return 0;
  }

  return std::unexpected(Error {
      .code = ErrorCode::SolverError,
      .message = "SDDP produced no iteration results",
  });
}

}  // namespace gtopt
