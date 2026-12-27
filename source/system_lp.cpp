/**
 * @file      system_lp.cpp
 * @brief     Implementation of SystemLP class for power system LP formulation
 * @date      Tue Apr  8 01:20:31 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the SystemLP class, which is responsible for creating
 * and managing the linear programming formulation of power system planning
 * problems. It handles conversion of system components to their LP
 * representations, coordinates constraint generation across the system, and
 * provides utilities for adding constraints to the linear problem and
 * extracting results.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtopt/ampl_dispatch_registry.hpp>
#include <gtopt/annual_discount_rate.hpp>
#include <gtopt/approx_bytes.hpp>
#include <gtopt/basis_io.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus_island.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/kirchhoff_candidate.hpp>
#include <gtopt/kirchhoff_cycle_basis.hpp>
#include <gtopt/kirchhoff_tie_cycle.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/lindistflow_loops.hpp>
#include <gtopt/lindistflow_radiality.hpp>
#include <gtopt/line_direction.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/lp_name_spill.hpp>
#include <gtopt/map_reserve.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/prev_stage_link.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reliability_radial.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/risk_measure_lp.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/warn_once.hpp>

#include "gtopt/simulation_lp.hpp"
#include "gtopt/system_context.hpp"

namespace
{
using namespace gtopt;

/**
 * @brief Creates a collection of LP elements from system elements
 *
 * This function transforms a vector of system elements into a collection
 * of their corresponding LP representations.
 *
 * @tparam Out Output LP element type
 * @tparam Inp Input system element type
 * @tparam InputContext Type of input context
 * @param input_context Context for input processing
 * @param input Vector of system elements to transform
 * @return Collection of LP elements
 */
template<typename Out, typename Inp, typename InputContext>
auto make_collection(InputContext& input_context, const std::vector<Inp>& input)
    -> Collection<Out>
{
  // Construct each LP object directly in its vector slot.  `Out{element, ...}`
  // still copies the (preserved) system element into the LP object — the array
  // outlives the collection and is reused by `rebuild_collections_if_needed` —
  // but emplacing avoids the extra per-element MOVE that `std::ranges::to`
  // incurred when materialising each `transform` prvalue and then moving it
  // into the vector (Line(&&)/LineLP(&&) churn, ~3% of LP-build CPU on
  // large systems).
  std::vector<Out> elements;
  elements.reserve(input.size());
  for (const auto& element : input) {
    elements.emplace_back(element, input_context);
  }
  return Collection<Out> {std::move(elements)};
}

/**
 * @brief Creates a collection of LP elements from optional system elements
 *
 * Overload for optional vector input that handles the case when the input
 * vector might not be present.
 *
 * @tparam Out Output LP element type
 * @tparam Inp Input system element type
 * @tparam InputContext Type of input context
 * @param input_context Context for input processing
 * @param input Optional vector of system elements
 * @return Collection of LP elements or empty collection if input is empty
 */
template<typename Out, typename Inp, typename InputContext>
auto make_collection(InputContext& input_context,
                     const std::optional<std::vector<Inp>>& input)
    -> Collection<Out>
{
  if (input) [[likely]] {
    return make_collection<Out>(input_context, *input);
  }
  return Collection<Out> {};
}

//
//
//

/// Run one element's `add_to_lp` under the LP-assembly failure policy
/// (lp_build_error.hpp): every failure is fatal and carries the element
/// context.  Bus and Line go through here like every other element.
///
///   * `LpBuildError` (raised via `fail_lp`) — already carries the
///     element context; re-thrown as is.
///   * any other `std::exception` (runtime / logic / bad_optional_access
///     / bad_alloc …) — re-thrown as an `LpBuildError` with class, uid,
///     name, scenario and stage and the original message, so a half-built
///     element is never silently skipped.
///   * `return false` — not a silent skip any more: it becomes an
///     `LpBuildError` too.
///
/// @p build runs the element's build step (default: its `add_to_lp`); the
/// UserModel variable pre-pass passes `add_variables_to_lp` instead.
template<typename ElementLP, typename Build>
bool add_element_to_lp_or_throw(ElementLP& e,
                                SystemContext& system_context,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                LinearProblem& lp,
                                Build build)
{
  const auto context = [&](std::string message)
  {
    auto info = detail::lp_error_context(e);
    info.scenario = scenario.uid();
    info.stage = stage.uid();
    info.detail = std::move(message);
    return info;
  };

  bool ok = false;
  try {
    ok = build(e, system_context, scenario, stage, lp);
  } catch (const LpBuildError& ex) {
    SPDLOG_ERROR("{}", ex.what());
    throw;
  } catch (const std::exception& ex) {
    auto info = context(ex.what());
    SPDLOG_ERROR("{}", format_lp_build_error(info));
    throw LpBuildError {std::move(info)};
  }
  if (!ok) [[unlikely]] {
    auto info = context("add_to_lp returned false without raising an error");
    SPDLOG_ERROR("{}", format_lp_build_error(info));
    throw LpBuildError {std::move(info)};
  }
  return true;
}

template<typename ElementLP>
bool add_element_to_lp_or_throw(ElementLP& e,
                                SystemContext& system_context,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                LinearProblem& lp)
{
  return add_element_to_lp_or_throw(
      e,
      system_context,
      scenario,
      stage,
      lp,
      [](auto& el, auto& sc, const auto& scen, const auto& stg, auto& l)
      { return el.add_to_lp(sc, scen, stg, l); });
}

constexpr auto add_to_lp(auto& collections,
                         SystemContext& system_context,
                         const ScenarioLP& scenario,
                         const StageLP& stage,
                         LinearProblem& lp)
{
  const bool use_single_bus = system_context.options().use_single_bus();

  // LP-layer backstop for callers that skip validate_planning (direct
  // SystemLP builds in tests / embedders): an empty block span would
  // leave the many unguarded stage.blocks().front() / .back() sites
  // across the elements reading an empty container (UB).  The
  // validation rejects count_block == 0 / first_block >= n_blocks before
  // a normal run reaches the LP; this is the same rule at the build.
  if (stage.blocks().empty()) {
    throw LpBuildError {{.class_name = "Stage",
                         .uid = stage.uid(),
                         .scenario = scenario.uid(),
                         .stage = stage.uid(),
                         .field = "count_block",
                         .expected = "a stage span of at least one block",
                         .detail =
                             "the stage selects no blocks; validate_planning "
                             "rejects this input before a normal run"}};
  }

  // UserModel variable pre-pass (internal #944): the block/stage columns of
  // EVERY bundled variable are built once, right before the first
  // UserConstraint / UserModel element of this (scenario, stage), so a
  // standalone constraint can reference a variable bundled in a model.
  // The models' constraints are built later in their own slot (after the
  // standalone constraints), so the row order is unchanged; only the model
  // columns move ahead of the standalone constraint rows / slacks.
  bool user_model_vars_built = false;
  const auto build_user_model_vars = [&]
  {
    if (std::exchange(user_model_vars_built, true)) {
      return;
    }
    for (auto& um : std::get<Collection<UserModelLP>>(collections).elements()) {
      add_element_to_lp_or_throw(
          um,
          system_context,
          scenario,
          stage,
          lp,
          [](auto& el, auto& sc, const auto& scen, const auto& stg, auto& l)
          { return el.add_variables_to_lp(sc, scen, stg, l); });
    }
  };

  const auto visitor = [&](auto& e) -> bool
  {
    using T = std::decay_t<decltype(e)>;

    // Passive parameter-carrier elements (Fuel, Emission Commit-1, …)
    // have no `add_to_lp` method by design — they exist in the
    // collection only so `SystemContext::element<T>(...)` can resolve
    // them.  Skip them at compile time.  The `HasAddToLp` capability
    // concept is the single source of truth for "this element type
    // contributes LP rows / cols / coefficients" — a discriminator, not
    // an enforced interface (output-only / planning-level elements are
    // skipped here and handled by their own pass).
    if constexpr (!HasAddToLp<T>) {
      return true;
    } else {
      // Bus / Line are skipped under the single-bus override (only the
      // single bus itself is built); every other element always builds.
      if constexpr (std::is_same_v<T, BusLP>) {
        if (use_single_bus && !system_context.system().is_single_bus(e.id())) {
          return true;
        }
      } else if constexpr (std::is_same_v<T, LineLP>) {
        if (use_single_bus) {
          return true;
        }
      } else if constexpr (std::is_same_v<T, UserConstraintLP>) {
        build_user_model_vars();
      } else if constexpr (std::is_same_v<T, UserModelLP>) {
        // Variables were built by the pre-pass: only the constraints here.
        build_user_model_vars();
        return add_element_to_lp_or_throw(
            e,
            system_context,
            scenario,
            stage,
            lp,
            [](auto& el, auto& sc, const auto& scen, const auto& stg, auto& l)
            { return el.add_constraints_to_lp(sc, scen, stg, l); });
      }
      return add_element_to_lp_or_throw(e, system_context, scenario, stage, lp);
    }
  };

  const auto count = visit_elements(collections, visitor);
  if (count == 0) [[unlikely]] {
    SPDLOG_WARN("No active elements found for scenario {} in stage {}",
                scenario.uid(),
                stage.uid());
  }

  return count;
}

/// @brief Planning-level (coarse-scope) build passes for one (scene, phase)
/// cell.  Runs once, AFTER the per-(scenario, stage) `add_to_lp` loop.
///
/// Two ordered sweeps over all collections:
///   1. phase scope  — recourse / per-phase state variables (piece 5);
///   2. global scope — the FutureCost α terminal cut + annual caps (piece 2),
/// so the global sweep can reference state columns the phase sweep just
/// registered.  Each element is dispatched via `if constexpr (HasAddTo*Lp<T>)`;
/// passive / per-block-only elements are skipped at compile time.  No current
/// element provides either method, so both sweeps are inert no-ops until
/// `FutureCostLP` / `UserModelLP` land — the `[[maybe_unused]]` markers keep
/// `-Werror` happy while every `if constexpr` branch is the (discarded) `else`.
///
/// @return total participating-element count across both sweeps.
constexpr auto add_to_planning_lp(
    auto& collections,
    [[maybe_unused]] SystemContext& system_context,
    [[maybe_unused]] const SceneLP& scene,
    [[maybe_unused]] const PhaseLP& phase,
    [[maybe_unused]] LinearProblem& lp)
{
  const auto phase_visitor = [&](auto& e) -> bool
  {
    using T = std::decay_t<decltype(e)>;
    if constexpr (HasAddToPhaseLp<T>) {
      return e.add_to_phase_lp(system_context, scene, phase, lp);
    } else {
      return true;
    }
  };
  const auto global_visitor = [&](auto& e) -> bool
  {
    using T = std::decay_t<decltype(e)>;
    if constexpr (HasAddToGlobalLp<T>) {
      return e.add_to_global_lp(system_context, scene, phase, lp);
    } else {
      return true;
    }
  };

  const auto phase_count = visit_elements(collections, phase_visitor);
  const auto global_count = visit_elements(collections, global_visitor);
  return phase_count + global_count;
}

/// @brief Coarse-scope column pre-pass for one (scene, phase) cell.  Runs
/// once, BEFORE the per-(scenario, stage) `add_to_lp` loop, so the single
/// cell column of a `phase` / `global`-scoped DecisionVariable is already
/// registered with the AMPL resolver when block- and stage-scoped user
/// constraints are assembled.  (Built in the planning pass instead, those
/// terms used to be dropped as 0 — the row then read e.g. `x <= 0`.)
///
/// @return participating-element count.
constexpr auto add_cell_cols_to_lp(auto& collections,
                                   SystemContext& system_context,
                                   const SceneLP& scene,
                                   const PhaseLP& phase,
                                   LinearProblem& lp)
{
  const auto visitor = [&](auto& e) -> bool
  {
    using T = std::decay_t<decltype(e)>;
    if constexpr (HasAddCellCols<T>) {
      // A failed pre-pass would leave every reference to the cell column
      // unresolved: fail loudly with the element named, instead of the
      // silently discarded `false` / context-free exception of before.
      bool ok = false;
      try {
        ok = e.add_cell_cols(system_context, scene, phase, lp);
      } catch (const std::exception& ex) {
        throw std::runtime_error(
            std::format("{} uid={}: coarse-scope column pre-pass failed "
                        "(scene {}, phase {}): {}",
                        T::Element::class_name.full_name(),
                        e.uid(),
                        scene.uid(),
                        phase.uid(),
                        ex.what()));
      }
      if (!ok) {
        throw std::runtime_error(
            std::format("{} uid={}: coarse-scope column pre-pass failed "
                        "(scene {}, phase {})",
                        T::Element::class_name.full_name(),
                        e.uid(),
                        scene.uid(),
                        phase.uid()));
      }
      return true;
    } else {
      return true;
    }
  };
  return visit_elements(collections, visitor);
}

/// @brief Pin orphaned theta variables in disconnected bus islands.
///
/// After all elements are added to the LP for a (scenario, stage), some
/// buses may have theta columns that are not connected to any reference
/// bus through active Kirchhoff rows.  This happens when a line becomes
/// inactive at a particular stage, splitting the network.
///
/// For each connected component that lacks a reference bus we pin the
/// first theta to zero, preventing free-floating angles and unreliable
/// LMPs.
void fix_stage_islands(const auto& collections,
                       const ScenarioLP& scenario,
                       const StageLP& stage,
                       LinearProblem& lp)
{
  const auto& bus_coll = std::get<Collection<BusLP>>(collections);
  const auto& buses = bus_coll.elements();
  const auto& lines = std::get<Collection<LineLP>>(collections).elements();
  const auto n_buses = buses.size();
  if (n_buses <= 1 || stage.blocks().empty()) {
    return;
  }

  const auto first_buid = stage.blocks().front().uid();

  // Identify which buses have theta columns and which are references.
  // has_theta[i] is true when bus i created theta columns for this stage.
  std::vector<bool> has_theta(n_buses, false);
  std::vector<bool> is_reference(n_buses, false);
  std::size_t theta_count = 0;

  for (const auto& [i, bus] : enumerate(buses)) {
    if (bus.lookup_theta_col(scenario, stage, first_buid).has_value()) {
      has_theta[i] = true;
      ++theta_count;
    }
    if (bus.reference_theta().has_value()) {
      is_reference[i] = true;
    }
  }

  // Nothing to check if no theta columns exist (single-bus or no Kirchhoff)
  if (theta_count <= 1) {
    return;
  }

  // Build DSU over buses connected by active lines with Kirchhoff rows.
  // Use Collection::element_index(SingleId) to resolve bus references
  // (handles both Uid and Name variants).
  DisjointSetUnion dsu(n_buses);
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  for (const auto& line : lines) {
    if (!line.is_active(stage) || line.is_loop()) {
      continue;
    }
    // Only lines that created Kirchhoff rows connect buses electrically
    if (!line.has_theta_rows(st_key)) {
      continue;
    }
    // Resolve bus_a/bus_b via the Collection's uid/name maps.
    try {
      const auto idx_a =
          static_cast<std::size_t>(bus_coll.element_index(line.bus_a_sid()));
      const auto idx_b =
          static_cast<std::size_t>(bus_coll.element_index(line.bus_b_sid()));
      if (!has_theta[idx_a] || !has_theta[idx_b]) {
        continue;
      }
      dsu.unite(idx_a, idx_b);
    } catch (const std::out_of_range&) {
      continue;  // Bus not found in collection — skip line
    }
  }

  // For each connected component of theta-bearing buses, check if it
  // contains a reference bus.  If not, pin the first bus's theta to zero.
  std::unordered_map<std::size_t, bool> root_has_ref;
  std::unordered_map<std::size_t, std::size_t> root_first_theta;
  map_reserve(root_has_ref, n_buses);
  map_reserve(root_first_theta, n_buses);

  for (const auto i : iota_range(std::size_t {0}, n_buses)) {
    if (!has_theta[i]) {
      continue;
    }
    const auto root = dsu.find(i);
    if (is_reference[i]) {
      root_has_ref[root] = true;
    }
    if (!root_first_theta.contains(root)) {
      root_first_theta[root] = i;
    }
  }

  for (const auto& [root, first_idx] : root_first_theta) {
    if (root_has_ref.contains(root)) {
      continue;  // This component already has a reference bus
    }

    // Pin the first bus's theta columns to zero for all blocks
    const auto& bus = buses[first_idx];

    for (const auto& block : stage.blocks()) {
      const auto theta_col = bus.lookup_theta_col(scenario, stage, block.uid());
      if (theta_col) {
        auto& col = lp.col_at(*theta_col);
        col.lowb = 0.0;
        col.uppb = 0.0;
      }
    }

    // Per-stage runtime-island pin: emitted once per disconnected
    // component on every (scenario, stage) build, so a 50-stage / 16-
    // scene run produces hundreds of identical lines on cases with
    // any inactive lines.  Demoted to TRACE — visible only when the
    // user enables trace logging via `-T`/`--trace-log`.
    SPDLOG_TRACE(
        "Stage {}: bus uid={} pinned as runtime reference "
        "(theta=0) for disconnected island",
        stage.uid(),
        bus.uid());
  }
}

namespace
{

/// Cross-phase `_prev` chaining (`model_options.prev_stage_link = "phase"`).
///
/// For every (class, element, attribute) triple a user constraint
/// references as `<attr>_prev` (collected once before the cell builds into
/// `SimulationLP::prev_link_requests`), register THIS phase's terminal
/// column of that attribute as a cross-phase state source — one
/// `StateVariable` per (scenario, terminal stage, class, uid, attribute).
/// The first stage of the NEXT phase resolves its `_prev` term to an
/// incoming column (`<attr>_in`, created by the user-constraint resolver)
/// and defers a `PendingStateLink` naming exactly the key registered here;
/// `PlanningLP::tighten_scene_phase_links` then couples them, after which
/// the monolithic / cascade sequential pin and the SDDP forward pass fix
/// the incoming column to this column's value before the consuming LP
/// solves — the same propagation `block_state` decision variables and
/// reservoir volumes ride.
///
/// The producing column is the LAST block of the phase's last stage that
/// carries a column for the (element, attribute) — the terminal dispatch.
/// When there is none (element absent / inactive at the phase tail), no
/// state is registered: the consuming link stays unresolved, the
/// tightening pass logs the commissioning WARN, and the incoming column
/// keeps the legacy constant 0.
///
/// Runs at the end of the per-cell build, after the operational sweep
/// populated the per-cell AMPL registry and before `lp.flatten` — the only
/// point where the raw `LinearProblem` is still mutable.
void register_prev_phase_state_sources(SystemContext& system_context,
                                       const PhaseLP& phase,
                                       const SceneLP& scene,
                                       LinearProblem& lp)
{
  if (system_context.options().prev_stage_link() != PrevStageLink::phase) {
    return;
  }
  const auto& simulation = system_context.simulation();
  const auto& requests = simulation.prev_link_requests();
  if (requests.empty()) {
    return;
  }
  // Only a phase with a successor can produce a cross-phase state.
  if (!std::cmp_less(static_cast<Index>(phase.index()) + 1,
                     simulation.phases().size()))
  {
    return;
  }
  const auto& stages = phase.stages();
  if (stages.empty()) {
    return;
  }
  const StageLP& terminal_stage = stages.back();
  if (!terminal_stage.is_chronological() || terminal_stage.blocks().empty()) {
    return;
  }

  const auto request_uids = [&](std::string_view class_name,
                                const SimulationLP::PrevLinkRequest& req,
                                std::vector<Uid>& uids)
  {
    if (req.all_elements) {
      // `sum(class(all).attr_prev)` wildcard: every element of the class
      // in this cell.  The iterator emits unfiltered uids — filter
      // predicates do not change WHO may produce, and consumers defer
      // links only for the members their rows actually reference.
      if (const auto iter_fn = system_context.find_ampl_iter(class_name)) {
        iter_fn(
            system_context,
            &uids,
            +[](void* p, Uid uid)
            { static_cast<std::vector<Uid>*>(p)->push_back(uid); });
      }
      return;
    }
    // "uid:N" / bare-integer literal, else an element name.
    std::string_view digits = req.element_id;
    if (digits.starts_with("uid:")) {
      digits.remove_prefix(4);
    }
    if (!digits.empty()
        && std::ranges::all_of(
            digits, [](unsigned char c) { return std::isdigit(c) != 0; }))
    {
      Uid uid {};
      const auto [ptr, ec] =
          std::from_chars(digits.data(), digits.data() + digits.size(), uid);
      if (ec == std::errc {} && ptr == digits.data() + digits.size()) {
        uids.push_back(uid);
        return;
      }
    }
    if (const auto uid =
            system_context.lookup_ampl_element_uid(class_name, req.element_id))
    {
      uids.push_back(*uid);
    }
  };

  for (const auto& [class_name, reqs] : requests) {
    for (const auto& req : reqs) {
      std::vector<Uid> uids;
      request_uids(class_name, req, uids);
      for (const Uid uid : uids) {
        for (const auto& scenario : scene.scenarios()) {
          // Reverse block walk: the last block carrying a column is the
          // terminal dispatch (a zero-pmax tail block has no column).
          for (auto bit = terminal_stage.blocks().rbegin();
               bit != terminal_stage.blocks().rend();
               ++bit)
          {
            if (const auto col =
                    system_context.find_ampl_col(class_name,
                                                 uid,
                                                 req.attribute,
                                                 scenario.uid(),
                                                 terminal_stage.uid(),
                                                 bit->uid()))
            {
              system_context.add_state_col(
                  lp,
                  StateVariable::key(scenario,
                                     terminal_stage,
                                     prev_link_key_class_name(class_name),
                                     uid,
                                     prev_link_key_col_name(req.attribute)),
                  *col,
                  lp.get_col_scale(*col),
                  make_stage_context(scenario.uid(), terminal_stage.uid()),
                  // `attr_prev` links have no energy meaning: never
                  // relaxed by the SDDP elastic clones.
                  /*energy_equivalent_factor=*/0.0,
                  /*elastic_relax=*/false);
              break;  // one state per (scenario, stage, class, uid, attr)
            }
          }
        }
      }
    }
  }
}

}  // anonymous namespace

/// Build the LinearProblem from collections + flatten it, returning the
/// flat LP, fingerprint, and the LabelMaker used.  Used by the eager
/// `create_linear_interface` path (one-shot build at construction).
/// @p solver_infinity is queried from the owning `LinearInterface`
/// (via `infinity()`) before the call so that DblMax bounds are
/// normalised to the correct value.
///
/// @p reserve_cols / @p reserve_rows override the shape heuristic when
/// non-zero.  SystemLP caches the actual (ncols, nrows) from the first
/// flatten and feeds them back in on every subsequent rebuild, avoiding
/// vector-growth reallocations that the heuristic tends to undershoot.
constexpr auto flatten_from_collections(auto& collections,
                                        SystemContext& system_context,
                                        const PhaseLP& phase,
                                        const SceneLP& scene,
                                        const auto& flat_opts,
                                        double solver_infinity,
                                        size_t reserve_cols = 0,
                                        size_t reserve_rows = 0,
                                        OperationRunner* operations = nullptr)
{
  const auto eff_level =
      (flat_opts.row_with_name_map || flat_opts.col_with_names)
      ? LpNamesLevel::all
      : LpNamesLevel::none;
  // Label style (issue #508): `extended` points the maker at the
  // simulation's lazy ASCII-name cache; `compact` (default) keeps no cache
  // and renders the pre-#508 labels.  Nothing is built until a label is.
  const auto& simulation = system_context.simulation();
  const auto label_style = system_context.options().lp_label_style();
  const LabelMaker label_maker {
      eff_level,
      label_style,
      label_style == LpLabelStyle::extended ? &simulation.ascii_name_cache()
                                            : nullptr,
  };

  LinearProblem lp(as_label("gtopt", scene.uid(), phase.uid()));
  lp.set_label_maker(label_maker);
  // A `skip_matrix_build` flatten re-runs `add_to_lp` on a cell already
  // built (and label-checked) once: skip the duplicate-label map.
  lp.set_check_duplicate_labels(!flat_opts.skip_matrix_build);
  // `lp_matrix_options.deferred_label_check` (default true): one sorted
  // hash pass at flatten instead of a label hash-map insert per column /
  // row (the eager maps were ~45 % of a 22 M-column LP build).
  lp.set_defer_label_check(flat_opts.deferred_label_check.value_or(
      DefaultRef<Bool> {"lp-matrix", "deferred-label-check"}));
  lp.set_infinity(solver_infinity);
  lp.set_solver_name(flat_opts.solver_name);
  lp.set_variable_scale_map(system_context.options().variable_scale_map());

  // Pre-reserve capacity.  On the first call we use a shape heuristic
  // (elements × blocks × scenarios × constants).  On subsequent rebuilds
  // the caller passes the exact counts from the last flatten, killing
  // reallocation overhead.
  if (reserve_cols > 0 || reserve_rows > 0) {
    lp.reserve(reserve_cols, reserve_rows);
  } else {
    const auto n_elements = count_all_elements(collections);
    size_t total_blocks = 0;
    for (auto&& stage : phase.stages()) {
      total_blocks += stage.blocks().size();
    }
    const auto n_scenarios = scene.scenarios().size();
    constexpr size_t cols_per_element = 3;
    constexpr size_t rows_per_element = 2;
    const auto est_cols =
        n_elements * total_blocks * n_scenarios * cols_per_element;
    const auto est_rows =
        n_elements * total_blocks * n_scenarios * rows_per_element;
    lp.reserve(est_cols, est_rows);
  }

  const auto& sc_opts = system_context.options();
  const bool kirchhoff_active =
      !sc_opts.use_single_bus() && sc_opts.use_kirchhoff();
  const bool is_cycle_basis = kirchhoff_active
      && sc_opts.kirchhoff_mode() == KirchhoffMode::cycle_basis;
  // Theta-pin sweep is needed only in node_angle mode — cycle_basis
  // has no theta variables to pin.
  const bool check_islands = kirchhoff_active && !is_cycle_basis;
  const bool use_candidate_kvl =
      kirchhoff_active && sc_opts.candidate_line_kvl_disjunctive();

  // One-time per-cell INFO so operators can confirm which Kirchhoff
  // formulation actually fires.  Without this the JSON might say
  // ``kirchhoff_mode: "cycle_basis"`` while the cell silently fell
  // back to node_angle (e.g. when the cascade level filter dropped
  // the override) — an invisible failure mode for a flag whose only
  // payoff is LP-size reduction.
  if (kirchhoff_active) {
    SPDLOG_DEBUG("system_lp: kirchhoff_mode={} (cycle_basis={})",
                 enum_name(sc_opts.kirchhoff_mode()),
                 is_cycle_basis ? "yes" : "no");
  }

  // Coarse-scope cell columns first (see add_cell_cols_to_lp), so every
  // operational row below can reference them.
  add_cell_cols_to_lp(collections, system_context, scene, phase, lp);

  // Risk-averse objective (`model_options.risk_measure = cvar`): record
  // the column range and objective-constant delta of every
  // (scenario, stage) build call, so the CVaR pass below can read each
  // scenario's cost off the coefficients the elements wrote.  Empty (no
  // bookkeeping, LP untouched) for the default `expected`.  Monolithic
  // only: under SDDP / cascade the risk measure is the NESTED mean-CVaR of
  // the backward pass (`sddp_nested_cvar.hpp`), applied to the cuts, and
  // every (scene, phase) LP keeps its expected-cost objective.
  const bool use_cvar = sc_opts.risk_measure() != RiskMeasure::expected
      && sc_opts.method_type_enum() == MethodType::monolithic;
  std::vector<CvarScenarioInput> cvar_inputs;
  if (use_cvar) {
    cvar_inputs.reserve(scene.scenarios().size());
    for (const auto& scenario : scene.scenarios()) {
      cvar_inputs.push_back({
          .uid = scenario.uid(),
          .probability = scenario.probability_factor(),
      });
    }
  }

  const bool use_ldf_radiality =
      sc_opts.use_lindistflow() && sc_opts.ldf_radiality();
  const bool use_reliability =
      sc_opts.reliability_mode() != ReliabilityMode::none;
  const bool use_ldf_loops =
      sc_opts.use_lindistflow() && sc_opts.ldf_loop_rows() != LdfLoopRows::off;

  // One tie-cycle log line per build (the first stage that has any).
  bool tie_cycles_logged = false;

  // Three-phase LinDistFlow (`ldf_phase_model = coupled`): the AC checks
  // run a per-phase power flow without the mutual impedance.
  const bool use_ldf_coupled = sc_opts.use_ldf_coupled();
  if (use_ldf_coupled && phase.index() == PhaseIndex {0}
      && scene.index() == SceneIndex {0})
  {
    const auto& mo = sc_opts.model_options();
    if (mo.ldf_ac_check.value_or(
            DefaultRef<std::string> {"model", "ldf-ac-check"})
            != "off"
        || mo.ac_check.value_or(DefaultRef<std::string> {"model", "ac-check"})
            != "off")
    {
      SPDLOG_WARN(
          "ldf_phase_model = coupled: the AC check is a per-phase power "
          "flow without the mutual impedance of Line.ldf_mutual_*; its "
          "voltage errors include the coupling");
    }
  }

  // Process all active stages in phase
  for (auto&& stage : phase.stages()) {
    // Process all active scenarios in simulation
    for (auto&& [scenario_pos, scenario] : enumerate(scene.scenarios())) {
      const auto cvar_col_begin = lp.get_numcols();
      const auto cvar_constant_begin = lp.get_obj_constant();
      add_to_lp(collections, system_context, scenario, stage, lp);
      // Overflow-spill inflow cap: needs every junction-balance term of
      // the cell, so it runs after the whole add_to_lp pass (no-op for
      // reservoirs under spill_mode = free).
      for (auto& rsv :
           std::get<Collection<ReservoirLP>>(collections).elements())
      {
        rsv.add_overflow_inflow_cap(system_context, scenario, stage, lp);
      }
      // Output ranges of the reserves: they need the status columns and the
      // status-gated reserve rows of every commitment.
      ReserveProvisionLP::add_output_ranges(
          std::get<Collection<ReserveProvisionLP>>(collections).elements(),
          system_context,
          scenario,
          stage,
          lp);
      if (operations != nullptr) {
        operations->build(system_context, scenario, stage, lp);
      }
      if (use_cvar) {
        auto& in = cvar_inputs[static_cast<std::size_t>(scenario_pos)];
        in.col_ranges.emplace_back(static_cast<Index>(cvar_col_begin),
                                   static_cast<Index>(lp.get_numcols()));
        in.obj_constant += lp.get_obj_constant() - cvar_constant_begin;
      }

      // Switchable (LineCommitment) lines, indexed like the lines.
      const auto& lines_coll = std::get<Collection<LineLP>>(collections);
      const auto& lcoms_coll =
          std::get<Collection<LineCommitmentLP>>(collections);
      std::vector<bool> switchable;
      if (use_candidate_kvl || !lcoms_coll.elements().empty()) {
        switchable.assign(lines_coll.elements().size(), false);
        for (const auto& lcom : lcoms_coll.elements()) {
          const auto li = static_cast<std::size_t>(
              lines_coll.element_index(lcom.line_sid()));
          if (li < switchable.size()) {
            switchable[li] = true;
          }
        }
      }

      // Existing-path big-M bound of the switchable lines
      // (`kvl_big_m_mode = shortest_path`): +inf entries otherwise.
      std::vector<double> switchable_path_m;
      if (!lcoms_coll.elements().empty() && kirchhoff_active
          && sc_opts.kvl_big_m_mode() == KvlBigMMode::shortest_path)
      {
        switchable_path_m = kirchhoff::candidate::path_bounds(
            system_context,
            scenario,
            stage,
            lp,
            std::get<Collection<BusLP>>(collections),
            lines_coll,
            switchable);
        if (!is_cycle_basis) {
          for (const auto& lcom : lcoms_coll.elements()) {
            const auto li = static_cast<std::size_t>(
                lines_coll.element_index(lcom.line_sid()));
            if (li < switchable_path_m.size()) {
              lcom.tighten_kvl_big_m(
                  scenario, stage, lp, switchable_path_m[li]);
            }
          }
        }
      }

      // Candidate lines (new corridors): disjunctive KVL, opt-in via
      // `model_options.candidate_line_kvl_disjunctive`.  Default off:
      // no candidate is resolved and the LP is unchanged.
      kirchhoff::candidate::CandidateKvls candidate_kvls;
      if (use_candidate_kvl) {
        candidate_kvls = kirchhoff::candidate::resolve(
            system_context,
            scenario,
            stage,
            lp,
            std::get<Collection<BusLP>>(collections),
            lines_coll,
            switchable);
        if (!is_cycle_basis) {
          std::ignore = kirchhoff::candidate::rewrite_node_angle_rows(
              system_context,
              scenario,
              stage,
              lp,
              std::get<Collection<BusLP>>(collections),
              lines_coll,
              candidate_kvls);
        }
      }

      // cycle_basis: emit the per-cycle KVL rows now that every
      // LineLP::add_to_lp has finished creating its flow vars.  The
      // builder reads each line's flowp/flown/seg col maps and stamps
      // them into one row per fundamental cycle per block.  Skips
      // automatically when there are no cycles (radial network).
      if (is_cycle_basis) {
        const auto& buses = std::get<Collection<BusLP>>(collections);
        const auto& lines = std::get<Collection<LineLP>>(collections);
        const auto& line_commitments =
            std::get<Collection<LineCommitmentLP>>(collections);

        // OTS hookup (issue #509 v1): build a `line_idx → u_col` lookup
        // so the cycle row assembler can switch to the big-M
        // disjunctive form for any cycle that contains a switchable
        // line.  Empty when no LineCommitment rows exist, in which case
        // the lookup is left default-constructed (`add_kvl_rows` then
        // emits the standard equality rows — pre-OTS behaviour).
        kirchhoff::cycle_basis::SwitchableLineLookup switchable_lookup;
        if (!line_commitments.elements().empty()) {
          // Pre-resolve: (LineLP element_index → const LineCommitmentLP*)
          // so the cycle inner loop doesn't re-scan the commitment
          // array per edge.  Use a flat vector indexed by line_index
          // (uses sentinel `nullptr` for non-switchable lines); the
          // line count is small enough that a hash map is overkill.
          const auto n_lines = lines.elements().size();
          std::vector<const LineCommitmentLP*> by_line_idx(n_lines, nullptr);
          for (const auto& lcom : line_commitments.elements()) {
            const auto li =
                static_cast<std::size_t>(lines.element_index(lcom.line_sid()));
            if (li < n_lines) {
              by_line_idx[li] = &lcom;
            }
          }
          switchable_lookup = [by_line_idx = std::move(by_line_idx),
                               path_m = switchable_path_m,
                               &scenario,
                               &stage](std::size_t line_idx, BlockUid buid)
              -> std::optional<kirchhoff::cycle_basis::SwitchableEdge>
          {
            if (line_idx >= by_line_idx.size()) {
              return std::nullopt;
            }
            const auto* lcom = by_line_idx[line_idx];
            if (lcom == nullptr) {
              return std::nullopt;
            }
            const auto col = lcom->lookup_status_col(scenario, stage, buid);
            if (!col.has_value()) {
              return std::nullopt;
            }
            return kirchhoff::cycle_basis::SwitchableEdge {
                .u_col = *col,
                .big_m = lcom->line_commitment().kvl_big_m.value_or(0.0),
                .path_m = line_idx < path_m.size()
                    ? path_m[line_idx]
                    : std::numeric_limits<double>::infinity(),
            };
          };
        }

        kirchhoff::cycle_basis::add_kvl_rows(system_context,
                                             scenario,
                                             stage,
                                             lp,
                                             buses,
                                             lines,
                                             switchable_lookup,
                                             candidate_kvls);
      }

      // Cycles of zero-impedance ties: one split row per
      // tie cycle and block (`tie_cycle_mode = split`), so a loop of
      // ties carries no free circulating flow.  Logged once (first scene,
      // phase and scenario; first stage with a tie cycle).
      if (!sc_opts.use_single_bus()) {
        const auto tie_report = kirchhoff::tie_cycle::add_split_rows(
            system_context,
            scenario,
            stage,
            lp,
            std::get<Collection<BusLP>>(collections),
            lines_coll,
            switchable);
        if (!tie_cycles_logged && !tie_report.cycles.empty()
            && scenario_pos == 0 && phase.index() == PhaseIndex {0}
            && scene.index() == SceneIndex {0} && !flat_opts.skip_matrix_build)
        {
          tie_cycles_logged = true;
          kirchhoff::tie_cycle::log_report(
              tie_report,
              sc_opts.tie_cycle_mode() == TieCycleMode::split,
              stage);
        }
      }

      // Three-phase coupling: after every phase line has its drop row
      // and flow columns, before the loop rows read the angle drops.
      if (use_ldf_coupled) {
        for (auto& line : std::get<Collection<LineLP>>(collections).elements())
        {
          std::ignore =
              line.add_ldf_phase_coupling(system_context, scenario, stage, lp);
        }
      }

      // LinDistFlow radiality (reconfiguration): spanning-forest rows
      // over the in-service lines, after every line has its status.
      if (use_ldf_radiality) {
        const auto tree =
            add_ldf_radiality(system_context,
                              scenario,
                              stage,
                              lp,
                              std::get<Collection<BusLP>>(collections),
                              std::get<Collection<LineLP>>(collections));
        // Reliability indices (`reliability_mode`): on the parent
        // binaries of the radiality rows just built.
        if (use_reliability) {
          add_reliability_radial(
              system_context,
              scenario,
              stage,
              lp,
              tree,
              std::get<Collection<LineLP>>(collections),
              std::get<Collection<DemandLP>>(collections),
              std::get<Collection<ReliabilityZoneLP>>(collections));
        }
      }

      // LinDistFlow loop rows (meshed sectors): one linearised
      // angle-drop row per fundamental cycle and block.
      if (use_ldf_loops) {
        std::ignore =
            add_ldf_loop_rows(system_context,
                              scenario,
                              stage,
                              lp,
                              std::get<Collection<BusLP>>(collections),
                              std::get<Collection<LineLP>>(collections));
      }

      // node_angle: after all elements are added, check for
      // disconnected bus islands created by inactive lines and pin an
      // orphaned theta variable as a runtime reference if needed.
      if (check_islands) {
        fix_stage_islands(collections, scenario, stage, lp);
      }
    }
  }

  // Planning-level passes — coarse-scope constructs built ONCE per
  // (scene, phase) cell, after the per-(scenario, stage) operational build.
  // Inert until FutureCost (piece 2) / AMPL state vars (piece 5) provide the
  // `add_to_phase_lp` / `add_to_global_lp` hooks.  See add_to_planning_lp.
  add_to_planning_lp(collections, system_context, scene, phase, lp);

  // Cross-phase `_prev` state sources (prev_stage_link = "phase"): after
  // every element registered its columns and before the LP flattens.
  register_prev_phase_state_sources(system_context, phase, scene, lp);

  // `transition_integrality = selective`: with every element and user
  // constraint row in place, make binary the startup / shutdown columns
  // of the units that need it (no-op when no unit is selective).
  std::ignore = promote_selective_transitions(
      std::get<Collection<CommitmentLP>>(collections).elements(),
      system_context,
      lp);

  std::optional<CvarLayout> cvar_layout;
  if (use_cvar) {
    if (sc_opts.risk_rank_by() == RiskRankBy::cost) {
      // Endogenous tail: the costliest scenarios at the optimum.  Only the
      // upper-tail CVaR is convex (validation rejects the rest).
      if (sc_opts.risk_measure() != RiskMeasure::cvar
          || sc_opts.risk_tail() != RiskTail::upper)
      {
        throw std::invalid_argument(
            "risk_rank_by = 'cost' supports only risk_measure = 'cvar' with "
            "risk_tail = 'upper'");
      }
      cvar_layout = add_cvar_to_lp(lp,
                                   cvar_inputs,
                                   sc_opts.cvar_alpha(),
                                   sc_opts.cvar_weight(),
                                   sc_opts.scale_objective(),
                                   scene.uid(),
                                   phase.uid());
    } else {
      std::vector<double> prob;
      std::vector<double> index;
      for (const auto& scenario : scene.scenarios()) {
        const auto ri = scenario.risk_index();
        if (!ri) {
          throw std::invalid_argument(std::format(
              "risk_rank_by = 'index': scenario uid {} has no risk_index",
              scenario.uid().value()));
        }
        prob.push_back(scenario.probability_factor());
        index.push_back(*ri);
      }
      const auto q = tail_risk_weights(prob,
                                       index,
                                       sc_opts.cvar_alpha(),
                                       sc_opts.cvar_weight(),
                                       sc_opts.risk_measure(),
                                       sc_opts.risk_tail());
      cvar_layout = apply_tail_weights_to_lp(lp,
                                             cvar_inputs,
                                             q,
                                             sc_opts.risk_measure(),
                                             sc_opts.risk_tail(),
                                             sc_opts.cvar_alpha(),
                                             sc_opts.cvar_weight(),
                                             scene.uid(),
                                             phase.uid());
    }
  }

  // Lossless mode: rows naming one side of a signed flow are rewritten on
  // the signed column, once every element has written its rows.
  for (const auto& [row, count] : resolve_signed_flows(lp)) {
    if (first_time_key(std::format("lossless:relaxed:{}", row))) {
      SPDLOG_INFO(
          "lossless mode: {} row(s) '{}' limit one side of a signed flow "
          "from below; relaxed by the rating of the other direction",
          count,
          row);
    }
  }

  // Corrective N-1: its post-outage balances start from the finished base
  // balance rows (every element, losses included).
  if (!sc_opts.use_single_bus()
      && sc_opts.model_options().contingency_mode.value_or(
             DefaultRef<std::string> {"model", "contingency-mode"})
          == "corrective")
  {
    for (auto& bus : std::get<Collection<BusLP>>(collections).elements()) {
      for (const auto& scenario : scene.scenarios()) {
        for (const auto& stage : phase.stages()) {
          bus.record_balance_terms(scenario, stage, lp);
        }
      }
    }
  }

  // Compute LP fingerprint before flattening (structured metadata is still
  // available in the raw cols/rows vectors).  Skipped unless the user
  // requested fingerprint output (--lp-fingerprint).
  auto fingerprint = flat_opts.compute_fingerprint
      ? compute_lp_fingerprint(
            lp.get_cols(), lp.get_rows(), flat_opts.fingerprint_level)
      : LpFingerprint {};

  // Inject scene/phase context so the per-cell LP_QUALITY message
  // carries `[s14 p46]` like other SDDP info lines.  Local copy
  // because the caller's flat_opts is const.
  auto cell_flat_opts = flat_opts;
  cell_flat_opts.flatten_scene_uid = scene.uid();
  cell_flat_opts.flatten_phase_uid = phase.uid();

  auto flat_lp = lp.flatten(cell_flat_opts);

  // Fingerprint level 3: exact hash of the flat LP the solver receives.
  if (flat_opts.compute_fingerprint && flat_opts.fingerprint_level >= 3) {
    fingerprint.flat_hash = flat_lp_hash(flat_lp);
    fingerprint.flat_nnz = flat_lp.matval.size();
  }

  // The per-cell AMPL variable/metadata registry is only read to resolve
  // user constraints during the build above; it is never read after
  // flatten.  When the production solve path requests it
  // (`release_ampl_after_flatten`), free it now so user-constraint-heavy
  // cases (CEN PLEXOS, irrigation) don't carry the registry — hundreds of
  // MB at CEN scale — as dead weight through the solve.  Left off for the
  // direct PlanningLP/SystemLP APIs so white-box tests can inspect it.
  if (flat_opts.release_ampl_after_flatten) {
    system_context.simulation().release_ampl_cell(scene.index(), phase.index());
  }

  return std::tuple {std::move(flat_lp),
                     std::move(fingerprint),
                     label_maker,
                     std::move(cvar_layout)};
}

constexpr auto create_linear_interface(auto& collections,
                                       SystemContext& system_context,
                                       const PhaseLP& phase,
                                       const SceneLP& scene,
                                       const auto& flat_opts,
                                       OperationRunner* operations)
{
  // Use scene/phase UIDs in the problem name so that CoinLpIO does not
  // warn about "missing objective function name" when writing .lp files.
  // Create the solver interface first so we can query its infinity value.
  LinearInterface li(flat_opts.solver_name);

  auto [flat_lp, fingerprint, label_maker, cvar_layout] =
      flatten_from_collections(collections,
                               system_context,
                               phase,
                               scene,
                               flat_opts,
                               li.infinity(),
                               0,
                               0,
                               operations);

  // Opt-in LP size limits (options.resource_limits.max_lp_*; unset =
  // unlimited): refuse an oversized LP before it reaches the solver.
  if (auto err = check_lp_limits(system_context.options().resource_limits(),
                                 flat_lp.name,
                                 static_cast<std::size_t>(flat_lp.nrows),
                                 static_cast<std::size_t>(flat_lp.ncols),
                                 flat_lp.matval.size()))
  {
    throw ResourceLimitError(*err);
  }

  // Install the LabelMaker on the LinearInterface so labels on any
  // cols/rows added after load_flat() use the same LpNamesLevel as
  // the flatten() pass.
  li.set_label_maker(label_maker);

  // Install build-time LP validation thresholds.  When the option is
  // unset/disabled at the consumer site the hooks are O(1) no-ops; the
  // default behavior (enabled with the standard threshold envelope)
  // means validation runs by default for every (scene, phase) LP.
  li.set_validation_options(flat_opts.validation);
  // Default solver scaling (`auto_equilibrated`) may switch the solver's
  // own scaling off only on monolithic LPs: SDDP / cascade phase LPs carry
  // cut and pin_scale rows gtopt does not equilibrate
  // (solver_scaling_policy.hpp).
  li.set_solver_scaling_skip_allowed(system_context.options().method_type_enum()
                                     == MethodType::monolithic);
  // NaN / Inf entries met by flatten() (a NaN coefficient never reaches
  // the matrix): count them so the first solve refuses the LP.
  li.note_flat_non_finite(flat_lp);

  // `lp_matrix_options.share_label_meta` (default true): alias the label
  // metadata with the flat-LP snapshot instead of deep-copying it.
  li.set_share_label_meta(flat_opts.share_label_meta.value_or(
      DefaultRef<Bool> {"lp-matrix", "share-label-meta"}));

  // Branch on low_memory_mode:
  //
  //  * `off` (default): eagerly load the backend and stash the flat LP as
  //    an inert snapshot — current behavior.
  //
  //  * `snapshot` / `compress`: skip the initial `load_flat()` entirely.
  //    The snapshot is installed via `defer_initial_load`, which marks
  //    the backend as released so the first user-driven access goes
  //    through `ensure_backend()` → `reconstruct_backend()` → a single
  //    `load_flat()`.  Saves one full backend population per
  //    (scene, phase) under SDDP / cascade.
  if (flat_opts.low_memory_mode != LowMemoryMode::off) {
    li.set_low_memory(flat_opts.low_memory_mode,
                      select_codec(flat_opts.memory_codec));
    li.set_memory_checksum(flat_opts.memory_checksum);
    li.set_snapshot_label(std::format("scene {} phase {} (kind {})",
                                      scene.uid().value(),
                                      phase.uid().value(),
                                      static_cast<int>(system_context.kind())));
    // Drop the LP-file-name label metadata under low-memory mode when names
    // were not requested.  `col/row_labels_meta` exist only to synthesise
    // human-readable names for `write_lp` / failed-solve dumps; parquet
    // output uses the element-keyed collection index maps, NOT these labels.
    // On the 2y / CEN-scale cases they are ~1.3 GiB resident.  When dropped,
    // `generate_labels_from_maps` falls back to generic `c{i}` / `r{i}` names.
    // Off mode is untouched (labels always kept) — no regression; pass
    // `--lp-file` / `--lp-debug` (→ col_with_names) to keep real names.
    if (!flat_opts.col_with_names && !flat_opts.row_with_names) {
      flat_lp.label_meta = nullptr;
    } else if (flat_opts.name_store != nullptr && flat_lp.label_meta) {
      // Names kept: spill the (dominant-cost) structural label metadata to the
      // async store and free the resident copy.  `write_lp`'s
      // `generate_labels_from_maps` reloads it (cached) on demand.  Key is per
      // (kind, scene, phase) cell — aperture cells reuse (scene, phase) with a
      // reduced structure, so the SystemKind discriminator is mandatory.
      auto key = std::format("k{}_s{}_p{}",
                             static_cast<int>(system_context.kind()),
                             scene.uid().value(),
                             phase.uid().value());
      flat_opts.name_store->spill(
          key,
          LpLabelMeta {
              .col_labels = flat_lp.label_meta->col_labels_meta,
              .row_labels = flat_lp.label_meta->row_labels_meta,
          });
      li.set_name_store(flat_opts.name_store, std::move(key));
      flat_lp.label_meta = nullptr;
    }
    // Cross-scene dedup: all scenes of a phase share the matrix, costs
    // and scales and differ in a few bounds, so store each cell as an
    // XOR delta against one base per (kind, phase).  Must be attached
    // BEFORE `defer_initial_load`, which already compresses the snapshot
    // under `compress` — attaching it afterwards silently disabled dedup.
    if (flat_opts.low_memory_mode == LowMemoryMode::compress
        && flat_opts.dedup_registry != nullptr)
    {
      li.set_snapshot_dedup(flat_opts.dedup_registry,
                            std::format("k{}_p{}",
                                        static_cast<int>(system_context.kind()),
                                        phase.uid().value()));
    }
    li.defer_initial_load(std::move(flat_lp));
    // Eagerly compress the snapshot at build time under
    // ``compress`` so the build phase steady-state memory is the
    // compressed snapshot, not the uncompressed flat LP.  Without
    // this, every cell carries an uncompressed
    // ``FlatLinearProblem`` (matval / matind / collb / objval /
    // …) until the first iteration's ``release_backend`` fires —
    // which under ``compress`` on a CEN-scale case is hundreds
    // of MB per cell × N cells = a multi-GB peak that the build
    // work pool's ``max_process_rss_mb`` cannot bound (the limit
    // throttles dispatch, not in-flight allocation).
    //
    // After this call the per-cell footprint is ~10× smaller (lz4
    // ratio).  The first SDDP-pool visit decompresses + loads
    // into the live backend via the existing
    // ``ensure_backend`` → ``reconstruct_backend`` →
    // ``apply_post_load_replay`` path; subsequent visits hit the
    // same compressed snapshot.  ``snapshot`` mode keeps its
    // legacy uncompressed-snapshot behaviour (no compression
    // until release).
    if (flat_opts.low_memory_mode == LowMemoryMode::compress) {
      li.enable_compression();
    }
  } else {
    // Names off: keep no label metadata at all, as the low-memory branch
    // above does.  It exists only to synthesise names (write_lp, lp_debug,
    // error dumps — every one of those turns names on) and for the
    // index-tolerant MIP-start diagnostics, which print "unlabeled" /
    // `r{i}` without it.  The SDDP investment master's capacity-row lookup
    // opts back in to the row labels (`keep_row_label_meta`).
    // `lp_matrix_options.label_meta_without_names = true` restores the
    // previous behaviour (metadata always kept).
    if (!flat_opts.col_with_names && !flat_opts.row_with_names
        && !flat_opts.label_meta_without_names.value_or(
            DefaultRef<Bool> {"lp-matrix", "label-meta-without-names"})
        && flat_lp.label_meta != nullptr)
    {
      if (flat_opts.keep_row_label_meta) {
        // One transient copy of the row labels; the old bundle is freed on
        // reassignment (flatten is its only owner).
        flat_lp.label_meta = std::make_shared<const FlatLpMeta>(FlatLpMeta {
            .col_labels_meta = {},
            .row_labels_meta = flat_lp.label_meta->row_labels_meta,
        });
      } else {
        flat_lp.label_meta = nullptr;
      }
    }
    li.load_flat(flat_lp);
    // Retain the flat LP as an inert (uncompressed) snapshot.  Besides the
    // reconstruct/clone paths, the `scip_repair` MIP-start generator relies on
    // this: monolithic forces low_memory=off, so this branch is the ONLY place
    // the flat LP is kept resident for `LinearInterface::flat_lp_snapshot()` to
    // hand to apply_mip_start.  Do not drop it for off mode without rerouting
    // scip_repair (it self-skips when the snapshot is absent).
    li.save_snapshot(std::move(flat_lp));
  }
  return std::tuple {
      std::move(li), std::move(fingerprint), std::move(cvar_layout)};
}

void create_collections(const auto& system_context,
                        const auto& sys,
                        SystemLP::collections_t& colls)
{
  // NOTE: colls is system_lp.m_collections_, already default-constructed
  // (valid but empty) before this function is called.  Each collection must
  // be assigned before any later collection whose constructor looks it up via
  // InputContext::element_index — that path goes back into
  // system_lp.m_collections_ (i.e., colls), so the earlier entries must already
  // be present.
  // The deprecated SimpleCommitment has no LP class: it is folded into
  // a Commitment (System::fold_legacy_simple_commitments, run by
  // PlanningLP) before any SystemLP is built.
  if (!sys.simple_commitment_array.empty()) {
    throw std::invalid_argument(
        "System has an unfolded simple_commitment_array: call "
        "System::fold_legacy_simple_commitments() before building a "
        "SystemLP");
  }

  InputContext ic(system_context);

  std::get<Collection<BusLP>>(colls) =
      make_collection<BusLP>(ic, sys.bus_array);
  std::get<Collection<DemandLP>>(colls) =
      make_collection<DemandLP>(ic, sys.demand_array);
  std::get<Collection<GeneratorLP>>(colls) =
      make_collection<GeneratorLP>(ic, sys.generator_array);
  std::get<Collection<LineLP>>(colls) =
      make_collection<LineLP>(ic, sys.line_array);
  std::get<Collection<GeneratorProfileLP>>(colls) =
      make_collection<GeneratorProfileLP>(ic, sys.generator_profile_array);
  std::get<Collection<DemandProfileLP>>(colls) =
      make_collection<DemandProfileLP>(ic, sys.demand_profile_array);
  std::get<Collection<CapacityProfileLP>>(colls) =
      make_collection<CapacityProfileLP>(ic, sys.capacity_profile_array);
  std::get<Collection<DataCenterLP>>(colls) =
      make_collection<DataCenterLP>(ic, sys.datacenter_array);
  std::get<Collection<BatteryLP>>(colls) =
      make_collection<BatteryLP>(ic, sys.battery_array);
  std::get<Collection<CapacitorLP>>(colls) =
      make_collection<CapacitorLP>(ic, sys.capacitor_array);
  std::get<Collection<ThermalNodeLP>>(colls) =
      make_collection<ThermalNodeLP>(ic, sys.thermal_node_array);
  std::get<Collection<ThermalStorageLP>>(colls) =
      make_collection<ThermalStorageLP>(ic, sys.thermal_storage_array);
  std::get<Collection<HydrogenNodeLP>>(colls) =
      make_collection<HydrogenNodeLP>(ic, sys.hydrogen_node_array);
  std::get<Collection<HydrogenStorageLP>>(colls) =
      make_collection<HydrogenStorageLP>(ic, sys.hydrogen_storage_array);
  std::get<Collection<HydrogenDemandLP>>(colls) =
      make_collection<HydrogenDemandLP>(ic, sys.hydrogen_demand_array);
  std::get<Collection<AmmoniaNodeLP>>(colls) =
      make_collection<AmmoniaNodeLP>(ic, sys.ammonia_node_array);
  std::get<Collection<AmmoniaStorageLP>>(colls) =
      make_collection<AmmoniaStorageLP>(ic, sys.ammonia_storage_array);
  std::get<Collection<DieselNodeLP>>(colls) =
      make_collection<DieselNodeLP>(ic, sys.diesel_node_array);
  std::get<Collection<DieselTankLP>>(colls) =
      make_collection<DieselTankLP>(ic, sys.diesel_tank_array);
  std::get<Collection<DieselRouteLP>>(colls) =
      make_collection<DieselRouteLP>(ic, sys.diesel_route_array);
  std::get<Collection<DieselSupplyLP>>(colls) =
      make_collection<DieselSupplyLP>(ic, sys.diesel_supply_array);
  std::get<Collection<DieselDemandLP>>(colls) =
      make_collection<DieselDemandLP>(ic, sys.diesel_demand_array);
  std::get<Collection<CoalGradeLP>>(colls) =
      make_collection<CoalGradeLP>(ic, sys.coal_grade_array);
  std::get<Collection<CoalNodeLP>>(colls) =
      make_collection<CoalNodeLP>(ic, sys.coal_node_array);
  std::get<Collection<CoalStockpileLP>>(colls) =
      make_collection<CoalStockpileLP>(ic, sys.coal_stockpile_array);
  std::get<Collection<CoalRouteLP>>(colls) =
      make_collection<CoalRouteLP>(ic, sys.coal_route_array);
  std::get<Collection<CoalSupplyLP>>(colls) =
      make_collection<CoalSupplyLP>(ic, sys.coal_supply_array);
  std::get<Collection<CoalDemandLP>>(colls) =
      make_collection<CoalDemandLP>(ic, sys.coal_demand_array);
  std::get<Collection<FirewoodNodeLP>>(colls) =
      make_collection<FirewoodNodeLP>(ic, sys.firewood_node_array);
  std::get<Collection<FirewoodSupplyLP>>(colls) =
      make_collection<FirewoodSupplyLP>(ic, sys.firewood_supply_array);
  std::get<Collection<FirewoodDemandLP>>(colls) =
      make_collection<FirewoodDemandLP>(ic, sys.firewood_demand_array);
  std::get<Collection<LpgNodeLP>>(colls) =
      make_collection<LpgNodeLP>(ic, sys.lpg_node_array);
  std::get<Collection<LpgSupplyLP>>(colls) =
      make_collection<LpgSupplyLP>(ic, sys.lpg_supply_array);
  std::get<Collection<LpgDemandLP>>(colls) =
      make_collection<LpgDemandLP>(ic, sys.lpg_demand_array);
  std::get<Collection<KeroseneNodeLP>>(colls) =
      make_collection<KeroseneNodeLP>(ic, sys.kerosene_node_array);
  std::get<Collection<KeroseneSupplyLP>>(colls) =
      make_collection<KeroseneSupplyLP>(ic, sys.kerosene_supply_array);
  std::get<Collection<KeroseneDemandLP>>(colls) =
      make_collection<KeroseneDemandLP>(ic, sys.kerosene_demand_array);
  std::get<Collection<ThermalDemandLP>>(colls) =
      make_collection<ThermalDemandLP>(ic, sys.thermal_demand_array);
  std::get<Collection<CarrierConverterLP>>(colls) =
      make_collection<CarrierConverterLP>(ic, sys.carrier_converter_array);
  std::get<Collection<CommodityNodeLP>>(colls) =
      make_collection<CommodityNodeLP>(ic, sys.commodity_node_array);
  std::get<Collection<CommodityStorageLP>>(colls) =
      make_collection<CommodityStorageLP>(ic, sys.commodity_storage_array);
  std::get<Collection<CommodityDemandLP>>(colls) =
      make_collection<CommodityDemandLP>(ic, sys.commodity_demand_array);
  std::get<Collection<CarrierProcessLP>>(colls) =
      make_collection<CarrierProcessLP>(ic, sys.carrier_process_array);
  std::get<Collection<OperatingMapLP>>(colls) =
      make_collection<OperatingMapLP>(ic, sys.operating_map_array);
  std::get<Collection<AllowancePoolLP>>(colls) =
      make_collection<AllowancePoolLP>(ic, sys.allowance_pool_array);
  std::get<Collection<ReserveZoneLP>>(colls) =
      make_collection<ReserveZoneLP>(ic, sys.reserve_zone_array);
  std::get<Collection<ReserveProvisionLP>>(colls) =
      make_collection<ReserveProvisionLP>(ic, sys.reserve_provision_array);
  std::get<Collection<FuelLP>>(colls) =
      make_collection<FuelLP>(ic, sys.fuel_array);
  std::get<Collection<EmissionLP>>(colls) =
      make_collection<EmissionLP>(ic, sys.emission_array);
  std::get<Collection<EmissionZoneLP>>(colls) =
      make_collection<EmissionZoneLP>(ic, sys.emission_zone_array);
  std::get<Collection<EmissionSourceLP>>(colls) =
      make_collection<EmissionSourceLP>(ic, sys.emission_source_array);
  // Configuration commitments (`members`) add one member status element
  // per member generator, right before the configuration; commitments with
  // `status_sum` go after their terms.
  if (const auto expanded = expand_commitment_members(sys.commitment_array);
      !expanded.empty())
  {
    std::get<Collection<CommitmentLP>>(colls) =
        make_collection<CommitmentLP>(ic, expanded);
  } else {
    std::get<Collection<CommitmentLP>>(colls) =
        make_collection<CommitmentLP>(ic, sys.commitment_array);
  }
  std::get<Collection<DieselGeneratorLinkLP>>(colls) =
      make_collection<DieselGeneratorLinkLP>(ic,
                                             sys.diesel_generator_link_array);
  std::get<Collection<CoalGeneratorLinkLP>>(colls) =
      make_collection<CoalGeneratorLinkLP>(ic, sys.coal_generator_link_array);
  std::get<Collection<FirewoodGeneratorLinkLP>>(colls) =
      make_collection<FirewoodGeneratorLinkLP>(
          ic, sys.firewood_generator_link_array);
  std::get<Collection<FuelOilNodeLP>>(colls) =
      make_collection<FuelOilNodeLP>(ic, sys.fuel_oil_node_array);
  std::get<Collection<FuelOilTankLP>>(colls) =
      make_collection<FuelOilTankLP>(ic, sys.fuel_oil_tank_array);
  std::get<Collection<FuelOilRouteLP>>(colls) =
      make_collection<FuelOilRouteLP>(ic, sys.fuel_oil_route_array);
  std::get<Collection<FuelOilSupplyLP>>(colls) =
      make_collection<FuelOilSupplyLP>(ic, sys.fuel_oil_supply_array);
  std::get<Collection<FuelOilDemandLP>>(colls) =
      make_collection<FuelOilDemandLP>(ic, sys.fuel_oil_demand_array);
  std::get<Collection<FuelOilGeneratorLinkLP>>(colls) =
      make_collection<FuelOilGeneratorLinkLP>(
          ic, sys.fuel_oil_generator_link_array);
  std::get<Collection<LineCommitmentLP>>(colls) =
      make_collection<LineCommitmentLP>(ic, sys.line_commitment_array);
  // ConverterLP runs after CommitmentLP so the
  // battery's synthesized u_commit columns (created by
  // `expand_batteries`) are already stamped on the LP and can be
  // reused for charge-side gating — "one true source for u_commit".
  std::get<Collection<ConverterLP>>(colls) =
      make_collection<ConverterLP>(ic, sys.converter_array);
  std::get<Collection<InertiaZoneLP>>(colls) =
      make_collection<InertiaZoneLP>(ic, sys.inertia_zone_array);
  std::get<Collection<ReliabilityZoneLP>>(colls) =
      make_collection<ReliabilityZoneLP>(ic, sys.reliability_zone_array);
  std::get<Collection<InertiaProvisionLP>>(colls) =
      make_collection<InertiaProvisionLP>(ic, sys.inertia_provision_array);

  std::get<Collection<JunctionLP>>(colls) =
      make_collection<JunctionLP>(ic, sys.junction_array);
  std::get<Collection<WaterwayLP>>(colls) =
      make_collection<WaterwayLP>(ic, sys.waterway_array);
  std::get<Collection<FlowLP>>(colls) =
      make_collection<FlowLP>(ic, sys.flow_array);
  std::get<Collection<ReservoirLP>>(colls) =
      make_collection<ReservoirLP>(ic, sys.reservoir_array);
  std::get<Collection<ReservoirSeepageLP>>(colls) =
      make_collection<ReservoirSeepageLP>(ic, sys.reservoir_seepage_array);
  std::get<Collection<ReservoirDischargeLimitLP>>(colls) =
      make_collection<ReservoirDischargeLimitLP>(
          ic, sys.reservoir_discharge_limit_array);
  std::get<Collection<TurbineLP>>(colls) =
      make_collection<TurbineLP>(ic, sys.turbine_array);
  std::get<Collection<PumpLP>>(colls) =
      make_collection<PumpLP>(ic, sys.pump_array);
  std::get<Collection<ReservoirProductionFactorLP>>(colls) =
      make_collection<ReservoirProductionFactorLP>(
          ic, sys.reservoir_production_factor_array);

  // Water rights (NOT part of hydro topology)
  std::get<Collection<FlowRightLP>>(colls) =
      make_collection<FlowRightLP>(ic, sys.flow_right_array);
  std::get<Collection<VolumeRightLP>>(colls) =
      make_collection<VolumeRightLP>(ic, sys.volume_right_array);

  // Fuel storage
  std::get<Collection<LngTerminalLP>>(colls) =
      make_collection<LngTerminalLP>(ic, sys.lng_terminal_array);
  std::get<Collection<GasNodeLP>>(colls) =
      make_collection<GasNodeLP>(ic, sys.gas_node_array);
  std::get<Collection<GasSupplyLP>>(colls) =
      make_collection<GasSupplyLP>(ic, sys.gas_supply_array);
  std::get<Collection<GasDemandLP>>(colls) =
      make_collection<GasDemandLP>(ic, sys.gas_demand_array);
  std::get<Collection<GasPipeLP>>(colls) =
      make_collection<GasPipeLP>(ic, sys.gas_pipe_array);
  std::get<Collection<GasCompressorLP>>(colls) =
      make_collection<GasCompressorLP>(ic, sys.gas_compressor_array);
  std::get<Collection<GasTurbineLP>>(colls) =
      make_collection<GasTurbineLP>(ic, sys.gas_turbine_array);

  // DecisionVariableLP sits just before UserConstraintLP so its free
  // columns are registered with the AMPL resolver before any user
  // constraint that references ``decision_variable("X").value`` is
  // assembled.
  std::get<Collection<DecisionVariableLP>>(colls) =
      make_collection<DecisionVariableLP>(ic, sys.decision_variable_array);

  // PlantLP runs after CommitmentLP / GeneratorLP so the per-(scen,
  // stg) status_cols + generation_cols it references already exist.
  // Placed just before UserConstraintLP so the cap / commit / uniq
  // rows are recorded after every contributor column is built but
  // before any UserConstraint touches the LP.
  std::get<Collection<PlantLP>>(colls) =
      make_collection<PlantLP>(ic, sys.plant_array);
  // FlowgateLP reads the flow columns of its lines, and registers its own
  // `flow` for the user constraints built after it.
  std::get<Collection<FlowgateLP>>(colls) =
      make_collection<FlowgateLP>(ic, sys.flowgate_array);
  // FuelGroupLP reads the burn of its fuels (generator and commitment
  // columns), and registers its own `offtake`.
  std::get<Collection<FuelGroupLP>>(colls) =
      make_collection<FuelGroupLP>(ic, sys.fuel_group_array);
  // ReserveMarketLP runs after ReserveZoneLP / ReserveProvisionLP /
  // CommitmentLP: it reads their requirement rows, provision columns and
  // status columns.
  std::get<Collection<ReserveMarketLP>>(colls) =
      make_collection<ReserveMarketLP>(ic, sys.reserve_market_array);

  // UserConstraintLP is the last OPERATIONAL collection so user-constraint rows
  // are added after all other elements whose columns they reference.  The
  // block/stage columns of the UserModel-bundled variables are built just
  // before it (see the pre-pass in `add_to_lp`), so a standalone constraint
  // can reference them too.
  std::get<Collection<UserConstraintLP>>(colls) =
      make_collection<UserConstraintLP>(ic, sys.user_constraint_array);

  // UserModelLP (generic AMPL capture, piece 3) sits after UserConstraintLP:
  // it reuses the same resolver/registry and may reference any column built
  // above.  Its internal DecisionVariableLP / UserConstraintLP delegates run
  // the standard build paths (its variables in the pre-pass above, its
  // constraints here).
  std::get<Collection<UserModelLP>>(colls) =
      make_collection<UserModelLP>(ic, sys.user_model_array);

  // FutureCostLP (planning-only) is populated last so its α cut can reference
  // the reservoir + AMPL terminal state columns built above.  It contributes
  // nothing to the operational stage pass (no add_to_lp); the planning pass
  // (`add_to_planning_lp`) dispatches its `add_to_global_lp` after the stage
  // loop.
  std::get<Collection<FutureCostLP>>(colls) =
      make_collection<FutureCostLP>(ic, sys.future_cost_array);

#ifdef GTOPT_EXTRA
  std::get<Collection<EmissionZoneLP>>(colls) =
      make_collection<EmissionZoneLP>(ic, sys.emission_zones);
  std::get<Collection<GeneratorEmissionLP>>(colls) =
      make_collection<GeneratorEmissionLP>(ic, sys.generator_emissions);
  std::get<Collection<DemandEmissionLP>>(colls) =
      make_collection<DemandEmissionLP>(ic, sys.demand_emissions);
#endif
}

/// Hoisted AMPL element-name + compound registration.
///
/// Element names and class-level compound recipes are
/// (scene, phase)-independent: each element has the same name in every
/// LP, and `line.flow = +flowp − flown` is the same recipe everywhere.
/// Populating these registries from inside the per-element `add_to_lp`
/// would require a mutex on the parallel scene-build loop, even though
/// every scene would write the identical entries.
///
/// Instead this helper runs once per `SimulationLP` via `std::call_once`
/// from the `SystemLP` constructor (see below).  That gives the registry
/// a single deterministic populate step regardless of whether the
/// `SystemLP` is built through `PlanningLP::create_systems` (parallel
/// across scenes) or directly by tests that construct one `SimulationLP`
/// + `SystemLP` pair.
/// `AmplActiveFn` for one LP class: the element's own `is_active(stage)`,
/// or nullopt when the uid is not in this cell's collection.
template<typename LP>
std::optional<bool> ampl_element_active(const SystemContext& sc,
                                        Uid element_uid,
                                        const StageLP& stage)
{
  try {
    const auto& element = sc.get_element(ObjectSingleId<LP> {element_uid});
    // Elements that need other elements to build (a generator's bus, a
    // waterway's junctions, a pipe's gas nodes) report `is_built`: active
    // but stranded = built nothing = an implicit-0 term, like inactive.
    if constexpr (requires { element.is_built(sc, stage); }) {
      return element.is_built(sc, stage);
    } else {
      return element.is_active(stage);
    }
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

/// `decision_variable` activity probe: a standalone DecisionVariable, else
/// one bundled in a UserModel (active when both the model and the
/// variable are), so a term on an inactive bundled variable is an
/// implicit 0 too (before only standalone variables were found and the
/// bundled one failed "unknown decision_variable").
std::optional<bool> decision_variable_active(const SystemContext& sc,
                                             Uid element_uid,
                                             const StageLP& stage)
{
  if (const auto active =
          ampl_element_active<DecisionVariableLP>(sc, element_uid, stage))
  {
    return active;
  }
  for (const auto& um : sc.elements<UserModelLP>()) {
    if (const auto* dv = um.find_variable(element_uid)) {
      return um.is_active(stage) && dv->is_active(stage);
    }
  }
  return std::nullopt;
}

template<typename LP, typename Array>
void register_element_names(SimulationLP& sim, const Array& arr)
{
  constexpr auto class_name = LP::Element::class_name.snake_case();
  for (const auto& obj : arr) {
    sim.register_ampl_element(class_name, obj.name, obj.uid);
  }
  sim.register_ampl_active(class_name, &ampl_element_active<LP>);
}

/// Interned names of the member commitments `expand_commitment_members`
/// synthesizes ("<config>:<generator>").  The AMPL registry keys are
/// string_views: input names live in the System, these live here
/// (node-stable set, process lifetime, one entry per distinct name).
[[nodiscard]] std::string_view intern_expanded_commitment_name(
    const std::string& name)
{
  static std::mutex mutex;
  static std::set<std::string, std::less<>> names;
  const std::scoped_lock lock {mutex};
  return *names.insert(name).first;
}

/// `register_element_names<CommitmentLP>` over the expanded commitment
/// list (a temporary): every name is interned first.
void register_expanded_commitment_names(SimulationLP& sim,
                                        const std::vector<Commitment>& arr)
{
  constexpr auto class_name = CommitmentLP::Element::class_name.snake_case();
  for (const auto& obj : arr) {
    sim.register_ampl_element(
        class_name, intern_expanded_commitment_name(obj.name), obj.uid);
  }
  sim.register_ampl_active(class_name, &ampl_element_active<CommitmentLP>);
}

void register_all_ampl_element_names(SimulationLP& sim, const System& sys)
{
  register_element_names<BatteryLP>(sim, sys.battery_array);
  register_element_names<CapacitorLP>(sim, sys.capacitor_array);
  register_element_names<ThermalNodeLP>(sim, sys.thermal_node_array);
  register_element_names<ThermalStorageLP>(sim, sys.thermal_storage_array);
  register_element_names<HydrogenNodeLP>(sim, sys.hydrogen_node_array);
  register_element_names<HydrogenStorageLP>(sim, sys.hydrogen_storage_array);
  register_element_names<HydrogenDemandLP>(sim, sys.hydrogen_demand_array);
  register_element_names<AmmoniaNodeLP>(sim, sys.ammonia_node_array);
  register_element_names<AmmoniaStorageLP>(sim, sys.ammonia_storage_array);
  register_element_names<DieselNodeLP>(sim, sys.diesel_node_array);
  register_element_names<DieselTankLP>(sim, sys.diesel_tank_array);
  register_element_names<DieselRouteLP>(sim, sys.diesel_route_array);
  register_element_names<DieselSupplyLP>(sim, sys.diesel_supply_array);
  register_element_names<DieselDemandLP>(sim, sys.diesel_demand_array);
  register_element_names<CoalGradeLP>(sim, sys.coal_grade_array);
  register_element_names<CoalNodeLP>(sim, sys.coal_node_array);
  register_element_names<CoalStockpileLP>(sim, sys.coal_stockpile_array);
  register_element_names<CoalRouteLP>(sim, sys.coal_route_array);
  register_element_names<CoalSupplyLP>(sim, sys.coal_supply_array);
  register_element_names<CoalDemandLP>(sim, sys.coal_demand_array);
  register_element_names<FirewoodNodeLP>(sim, sys.firewood_node_array);
  register_element_names<FirewoodSupplyLP>(sim, sys.firewood_supply_array);
  register_element_names<FirewoodDemandLP>(sim, sys.firewood_demand_array);
  register_element_names<LpgNodeLP>(sim, sys.lpg_node_array);
  register_element_names<LpgSupplyLP>(sim, sys.lpg_supply_array);
  register_element_names<LpgDemandLP>(sim, sys.lpg_demand_array);
  register_element_names<KeroseneNodeLP>(sim, sys.kerosene_node_array);
  register_element_names<KeroseneSupplyLP>(sim, sys.kerosene_supply_array);
  register_element_names<KeroseneDemandLP>(sim, sys.kerosene_demand_array);
  register_element_names<ThermalDemandLP>(sim, sys.thermal_demand_array);
  register_element_names<CarrierConverterLP>(sim, sys.carrier_converter_array);
  register_element_names<CommodityNodeLP>(sim, sys.commodity_node_array);
  register_element_names<CommodityStorageLP>(sim, sys.commodity_storage_array);
  register_element_names<CommodityDemandLP>(sim, sys.commodity_demand_array);
  register_element_names<CarrierProcessLP>(sim, sys.carrier_process_array);
  register_element_names<OperatingMapLP>(sim, sys.operating_map_array);
  register_element_names<AllowancePoolLP>(sim, sys.allowance_pool_array);
  register_element_names<BusLP>(sim, sys.bus_array);
  register_element_names<ConverterLP>(sim, sys.converter_array);
  register_element_names<DemandLP>(sim, sys.demand_array);
  register_element_names<EmissionLP>(sim, sys.emission_array);
  register_element_names<EmissionZoneLP>(sim, sys.emission_zone_array);
  register_element_names<EmissionSourceLP>(sim, sys.emission_source_array);
  register_element_names<FlowLP>(sim, sys.flow_array);
  register_element_names<DecisionVariableLP>(sim, sys.decision_variable_array);
  register_element_names<FlowRightLP>(sim, sys.flow_right_array);
  register_element_names<GasNodeLP>(sim, sys.gas_node_array);
  register_element_names<GasSupplyLP>(sim, sys.gas_supply_array);
  register_element_names<GasDemandLP>(sim, sys.gas_demand_array);
  register_element_names<GasPipeLP>(sim, sys.gas_pipe_array);
  register_element_names<GasCompressorLP>(sim, sys.gas_compressor_array);
  register_element_names<GasTurbineLP>(sim, sys.gas_turbine_array);
  register_element_names<FuelLP>(sim, sys.fuel_array);
  register_element_names<GeneratorLP>(sim, sys.generator_array);
  register_element_names<JunctionLP>(sim, sys.junction_array);
  register_element_names<LineLP>(sim, sys.line_array);
  register_element_names<ReserveProvisionLP>(sim, sys.reserve_provision_array);
  register_element_names<ReserveZoneLP>(sim, sys.reserve_zone_array);
  if (const auto expanded = expand_commitment_members(sys.commitment_array);
      !expanded.empty())
  {
    register_expanded_commitment_names(sim, expanded);
  } else {
    register_element_names<CommitmentLP>(sim, sys.commitment_array);
  }
  register_element_names<DieselGeneratorLinkLP>(
      sim, sys.diesel_generator_link_array);
  register_element_names<CoalGeneratorLinkLP>(sim,
                                              sys.coal_generator_link_array);
  register_element_names<FirewoodGeneratorLinkLP>(
      sim, sys.firewood_generator_link_array);
  register_element_names<FuelOilNodeLP>(sim, sys.fuel_oil_node_array);
  register_element_names<FuelOilTankLP>(sim, sys.fuel_oil_tank_array);
  register_element_names<FuelOilRouteLP>(sim, sys.fuel_oil_route_array);
  register_element_names<FuelOilSupplyLP>(sim, sys.fuel_oil_supply_array);
  register_element_names<FuelOilDemandLP>(sim, sys.fuel_oil_demand_array);
  register_element_names<FuelOilGeneratorLinkLP>(
      sim, sys.fuel_oil_generator_link_array);
  register_element_names<LineCommitmentLP>(sim, sys.line_commitment_array);
  register_element_names<InertiaZoneLP>(sim, sys.inertia_zone_array);
  register_element_names<ReliabilityZoneLP>(sim, sys.reliability_zone_array);
  register_element_names<InertiaProvisionLP>(sim, sys.inertia_provision_array);
  register_element_names<ReservoirLP>(sim, sys.reservoir_array);
  register_element_names<TurbineLP>(sim, sys.turbine_array);
  register_element_names<PumpLP>(sim, sys.pump_array);
  register_element_names<VolumeRightLP>(sim, sys.volume_right_array);
  register_element_names<WaterwayLP>(sim, sys.waterway_array);
  register_element_names<LngTerminalLP>(sim, sys.lng_terminal_array);
  register_element_names<PlantLP>(sim, sys.plant_array);
  register_element_names<FlowgateLP>(sim, sys.flowgate_array);
  register_element_names<FuelGroupLP>(sim, sys.fuel_group_array);
  register_element_names<ReserveMarketLP>(sim, sys.reserve_market_array);
  // Standalone user constraints (`user_constraint("X").rhs` / `.slack`) and
  // the volume-dependent discharge caps (iterable for `sum(...)`) resolve
  // by name like every other class.
  register_element_names<UserConstraintLP>(sim, sys.user_constraint_array);
  register_element_names<ReservoirDischargeLimitLP>(
      sim, sys.reservoir_discharge_limit_array);

  // UserModel bundles vars/constraints; register each sub-declaration under
  // the SAME AMPL class as its standalone counterpart so expressions resolve
  // `decision_variable("X")` / `user_constraint("Y")` uniformly whether the
  // declaration is standalone or bundled inside a UserModel.  The UserModel
  // element itself is not an AMPL-referenceable class (it has no LP attribute).
  {
    constexpr auto dv_class =
        DecisionVariableLP::Element::class_name.snake_case();
    constexpr auto uc_class =
        UserConstraintLP::Element::class_name.snake_case();
    for (const auto& um : sys.user_model_array) {
      for (const auto& dv : um.variable_array) {
        sim.register_ampl_element(dv_class, dv.name, dv.uid);
      }
      for (const auto& uc : um.constraint_array) {
        sim.register_ampl_element(uc_class, uc.name, uc.uid);
      }
    }

    // Scope-restricted DecisionVariables (coarse `scope` or single-`block`
    // selector): a user-constraint term that finds no column for one of
    // these at its (scenario, stage, block) is a scope mismatch, never the
    // implicit-zero leniency — see `register_ampl_scoped_element`.
    const auto register_scoped = [&](const DecisionVariable& dv)
    {
      if (auto desc = decision_variable_scope_restriction(dv)) {
        sim.register_ampl_scoped_element(dv_class, dv.uid, std::move(*desc));
      }
    };
    sim.register_ampl_active(dv_class, &decision_variable_active);
    std::ranges::for_each(sys.decision_variable_array, register_scoped);
    for (const auto& um : sys.user_model_array) {
      std::ranges::for_each(um.variable_array, register_scoped);
    }
  }

  // Intentional exception: ReservoirSeepageLP is exposed at the AMPL
  // level under "seepage", not the snake-case of its class name
  // ("reservoir_seepage").  Mirrors the constraint/variable name
  // emitted by `source/reservoir_seepage_lp.cpp`.
  {
    constexpr auto class_name = ReservoirSeepageLP::SeepageName;
    for (const auto& obj : sys.reservoir_seepage_array) {
      sim.register_ampl_element(class_name, obj.name, obj.uid);
    }
    // Activity probe too, so an inactive seepage term is an implicit 0
    // like every other class.
    sim.register_ampl_active(class_name,
                             &ampl_element_active<ReservoirSeepageLP>);
  }

  // All element names accumulated above — bulk-load the (class, name) -> uid
  // registry in one sorted pass (O(n log n)) instead of the former
  // per-element sorted-vector inserts (O(n^2)).
  sim.finalize_ampl_element_names();

  // AMPL parameter + iterator dispatch tables — populate via the helpers
  // in `ampl_dispatch_registry.cpp` (shims + registration glue).
  register_ampl_param_dispatchers(sim);
  register_ampl_variable_attributes(sim);
  register_ampl_iterator_dispatchers(sim);

  // `line.flow` is registered DIRECTLY by `LineLP::add_to_lp` as a signed
  // weighted sum of the underlying flowp/flown(/flows) columns, so it
  // needs no class-level compound here.  `line.loss` is registered the
  // same way (a weighted sum of the active loss mode's columns); the
  // lossp/lossn legs themselves are not exposed.

  // Class-level compound: `converter.flow = +discharge − charge`.
  // Mirrors `line.flow`: positive when the converter discharges the
  // battery into the grid (alias `discharge` → generator generation
  // column), negative when it charges from the grid (alias `charge` →
  // demand load column).  Both leg attributes are registered per-element
  // by `ConverterLP::add_to_lp` via `add_ampl_variable(..., DischargeName,
  // ...)` and `add_ampl_variable(..., ChargeName, ...)`.
  {
    constexpr auto converter_class = Converter::class_name.snake_case();
    sim.add_ampl_compound(converter_class,
                          ConverterLP::FlowName,
                          {
                              AmplCompoundLeg {
                                  .coefficient = +1.0,
                                  .source_attribute = BatteryLP::DischargeName,
                              },
                              AmplCompoundLeg {
                                  .coefficient = -1.0,
                                  .source_attribute = BatteryLP::ChargeName,
                              },
                          });
  }

  // ── options.* scalar allow-list (Phase 1d) ────────────────────────────
  //
  // Explicit allow-list (not full-open): only fields that are intended
  // to be referenceable from PAMPL user-constraints are exposed.  Bools
  // are surfaced as 0.0 / 1.0 so the constraint DSL can use them as
  // ordinary numeric coefficients.  Cached by value at registration —
  // options are immutable for the SimulationLP lifetime.
  {
    static constexpr std::string_view options_class = "options";
    const auto& opts = sim.options();
    // The canonical simulation.annual_discount_rate first (the rate the
    // stage discount factors use), then the deprecated options field.
    sim.add_ampl_scalar(options_class,
                        "annual_discount_rate",
                        effective_annual_discount_rate(sim.simulation(), opts));
    sim.add_ampl_scalar(
        options_class, "scale_objective", opts.scale_objective());
    sim.add_ampl_scalar(options_class, "scale_theta", opts.scale_theta());
    sim.add_ampl_scalar(
        options_class, "kirchhoff_threshold", opts.kirchhoff_threshold());
    sim.add_ampl_scalar(
        options_class, "use_kirchhoff", opts.use_kirchhoff() ? 1.0 : 0.0);
    sim.add_ampl_scalar(
        options_class, "use_single_bus", opts.use_single_bus() ? 1.0 : 0.0);
    sim.add_ampl_scalar(
        options_class, "use_line_losses", opts.use_line_losses() ? 1.0 : 0.0);
  }

  // ── Mode-driven AMPL suppression (Tier 1 / Tier 2) ───────────────────
  //
  // Translate planning-option flags into explicit class/attribute
  // suppression entries so that user-constraint references to modes
  // that are turned off get silently dropped rather than throwing.
  //
  // Rationale: a modeller writing `line('l1').flow <= 100` should not
  // have to know whether a particular run uses `use_single_bus=true`.
  // The constraint is vacuously inapplicable in that mode and should
  // stay in the file without breaking the run.
  //
  // Typos (e.g. `lineee('l1').flow`, `line('l1').flowx`) are still
  // caught because those class/attribute strings are not in the
  // suppression map — the strict branch in
  // `user_constraint_lp.cpp` will still throw.
  {
    const auto& opts = sim.options();
    constexpr auto line_cls = Line::class_name.snake_case();
    constexpr auto bus_cls = Bus::class_name.snake_case();

    // The three flags are independent:
    //   * !use_kirchhoff suppresses `bus.theta` (theta columns are not
    //     materialized without the Kirchhoff path).
    //   * use_single_bus suppresses the whole `line` and `flowgate` classes AND
    //     `bus.theta` (LineLP early-exits, Kirchhoff is moot).
    //   * kirchhoff_mode == cycle_basis suppresses `bus.theta` because
    //     the loop-flow formulation enforces KVL via per-cycle Σε·x·f
    //     sums on existing flow vars, so no θ column is ever created
    //     (`BusLP::needs_kirchhoff` short-circuits).
    // When several apply, `use_single_bus=true` is the most fundamental
    // reason and is registered last to win insert_or_assign.
    if (opts.kirchhoff_mode() == KirchhoffMode::cycle_basis) {
      sim.suppress_ampl_attribute(
          bus_cls, BusLP::ThetaName, "kirchhoff_mode=cycle_basis");
    }
    if (!opts.use_kirchhoff()) {
      sim.suppress_ampl_attribute(
          bus_cls, BusLP::ThetaName, "use_kirchhoff=false");
    }
    if (opts.use_single_bus()) {
      sim.suppress_ampl_class(line_cls, "use_single_bus=true");
      sim.suppress_ampl_class(Flowgate::class_name.snake_case(),
                              "use_single_bus=true");
      sim.suppress_ampl_attribute(
          bus_cls, BusLP::ThetaName, "use_single_bus=true");
    }
  }

  // ── Per-element optional attributes ─────────────────────────────────
  //
  // `capainst`, `capacost`, `expmod` are created by
  // `CapacityObjectBase::add_to_lp` only for elements where the stage's
  // `expcap * expmod > 0` (expansion is configured) OR the previous
  // phase publishes a state-backed capainst/capacost.  In practice the
  // vast majority of generators/demands/lines/etc. have no expansion,
  // so these columns are **absent by design per-element**.
  //
  // A user writing `sum(g in generator(all), g.capainst) <= budget`
  // should not have to pre-filter for expanding generators — missing
  // columns should drop silently from the sum.  Declaring the
  // attributes as suppressed (with an "inherently optional" reason)
  // reuses the mode-driven resolver path and achieves this.
  //
  // Typo protection is coarser for these attributes than for fully
  // required ones: `generator('g1').capainst` on a non-expanding g1
  // drops silently rather than throwing.  This is the accepted
  // trade-off — `resolve_single_col` still emits an `SPDLOG_WARN` for
  // unknown element names, so element-name typos remain visible.
  {
    constexpr std::string_view reason =
        "per-element: capacity expansion is opt-in";
    for (const auto& cls :
         {
             Generator::class_name.snake_case(),
             Demand::class_name.snake_case(),
             Line::class_name.snake_case(),
             Converter::class_name.snake_case(),
             Battery::class_name.snake_case(),
         })
    {
      sim.suppress_ampl_attribute(
          cls, CapacityObjectBase::CapainstName, reason);
      sim.suppress_ampl_attribute(
          cls, CapacityObjectBase::CapacostName, reason);
      sim.suppress_ampl_attribute(cls, CapacityObjectBase::ExpmodName, reason);
    }
  }
}

/// Uids (ascending) of the LinDistFlow buses whose island has no voltage
/// source, under ``model_options.ldf_isolated_bus_mode = drop`` (empty
/// otherwise).  @p log: emit the one warning (first scene / phase).
[[nodiscard]] std::vector<Uid> compute_ldf_isolated_buses(
    const System& system, const PlanningOptionsLP& opts, bool log)
{
  std::vector<Uid> uids;
  if (!opts.use_lindistflow()
      || opts.ldf_isolated_bus_mode() != LdfIsolatedBusMode::drop)
  {
    return uids;
  }
  const auto isolated = detect_ldf_isolated_buses(
      system.bus_array, system.line_array, system.generator_array, opts);
  if (isolated.empty()) {
    return uids;
  }
  uids.reserve(isolated.size());
  std::vector<std::string_view> names;
  constexpr std::size_t max_names = 10;
  for (const auto i : isolated) {
    const auto& bus = system.bus_array[i];
    uids.push_back(bus.uid);
    if (names.size() < max_names) {
      names.emplace_back(bus.name);
    }
  }
  std::ranges::sort(uids);
  if (log) {
    SPDLOG_WARN(
        "  LinDistFlow: {} bus(es) without an electrical path to a voltage "
        "source (no reference bus or generator in their island) get no "
        "voltage rows; their load is unserved (demand_fail){}: {}{} "
        "(model_options.ldf_isolated_bus_mode = keep restores the full rows)",
        isolated.size(),
        isolated.size() > max_names ? ", first 10" : "",
        std::ranges::to<std::string>(
            std::views::join_with(names, std::string_view {", "})),
        isolated.size() > max_names ? ", ..." : "");
  }
  return uids;
}

/// Why the LinDistFlow reactive-direction certificate is off, or empty
/// when it runs.  The AC correction loops (`ldf_ac_check = slp`,
/// `ac_check = derate`) book reactive losses / corrections of either
/// sign into the Q balances after the LP is built, which the static
/// bus classes cannot see.
[[nodiscard]] std::string_view ldf_q_direction_skip(
    const PlanningOptionsLP& opts)
{
  const auto& mo = opts.model_options();
  if (mo.ldf_ac_check.value_or(
          DefaultRef<std::string> {"model", "ldf-ac-check"})
      == "slp")
  {
    return "ldf_ac_check = slp";
  }
  if (mo.ac_check.value_or(DefaultRef<std::string> {"model", "ac-check"})
      == "derate")
  {
    return "ac_check = derate";
  }
  return {};
}

/// Signs a reactive injection can take: `lo < 0` → withdraw, `hi > 0` →
/// inject.
void mark_q_range(line_direction::BusInjection& f, double lo, double hi)
{
  if (lo < 0.0 && hi > 0.0) {
    f.both = true;
  } else if (hi > 0.0) {
    f.inject = true;
  } else if (lo < 0.0) {
    f.withdraw = true;
  }
}

/// Reactive-sign classification of the transport graph `edges` (see
/// `compute_line_decisions`): bus Q classes from every element of the
/// Q balance over the phase's stages and blocks, then
/// `line_direction::classify` with no KVL coupling (parallel circuits
/// stay `both`).
[[nodiscard]] std::vector<line_direction::LineClass> classify_reactive(
    const auto& collections,
    const PhaseLP& phase,
    const PlanningOptionsLP& opts,
    const auto& bus_index,
    std::span<const line_direction::Edge> edges)
{
  constexpr double inf = std::numeric_limits<double>::infinity();
  const auto& buses = std::get<Collection<BusLP>>(collections);
  std::vector<line_direction::BusInjection> q(buses.elements().size());
  const auto& stages = phase.stages();
  for (const auto& [bi, bus] : enumerate(buses.elements())) {
    auto& f = q[static_cast<std::size_t>(bi)];
    if (!opts.ldf_zone(bus.bus())) {
      f.both = true;  // no Q balance: boundary Q free
      continue;
    }
    const double shunt = bus.bus().shunt_q.value_or(0.0);
    mark_q_range(f, std::min(shunt, 0.0), std::max(shunt, 0.0));  // Q = b·w
  }
  for (const auto& gen :
       std::get<Collection<GeneratorLP>>(collections).elements())
  {
    const auto b = bus_index(gen.generator().bus);
    if (!b) {
      continue;
    }
    const auto& g = gen.generator();
    // As `GeneratorLP` builds Q: a Q column in [qmin, qmax] (±inf when
    // unset; the inverter capability is symmetric), else ratio·P at a
    // fixed power factor, else no Q.
    const bool fixed_pf = g.power_factor.has_value() && !g.qmin && !g.qmax
        && !g.q_capability_pu && !g.volt_var;
    const bool qcol = !fixed_pf && (g.has_inverter() || g.qmin || g.qmax);
    for (const auto& stage : stages) {
      if (!gen.is_active(stage)) {
        continue;
      }
      if (qcol) {
        mark_q_range(q[*b], g.qmin.value_or(-inf), g.qmax.value_or(inf));
        continue;
      }
      const double ratio = fixed_pf ? reactive_ratio(*g.power_factor) : 0.0;
      if (ratio == 0.0) {
        continue;
      }
      for (const auto& block : stage.blocks()) {
        const double pmin =
            gen.param_pmin(stage.uid(), block.uid()).value_or(0.0);
        // Q = ratio·P, P from min(pmin, 0) up (assumed unbounded above)
        const double q_lo = ratio * std::min(pmin, 0.0);
        const double q_hi = ratio * inf;
        mark_q_range(q[*b], std::min(q_lo, q_hi), std::max(q_lo, q_hi));
      }
    }
  }
  for (const auto& dem : std::get<Collection<DemandLP>>(collections).elements())
  {
    const auto b = bus_index(dem.demand().bus);
    if (!b) {
      continue;
    }
    // Withdrawal ratio·served (served ≥ 0): `qload` (per block) wins
    // over the power factor.  Q injection = −withdrawal.
    const double pf_ratio =
        reactive_ratio(dem.demand().power_factor.value_or(1.0));
    for (const auto& stage : stages) {
      if (!dem.is_active(stage)) {
        continue;
      }
      for (const auto& block : stage.blocks()) {
        const auto ql = dem.param_qload(stage.uid(), block.uid());
        const double w = ql && std::isfinite(*ql) ? *ql : pf_ratio;
        mark_q_range(q[*b], std::min(-w, 0.0), std::max(-w, 0.0));
      }
    }
  }
  for (const auto& cap :
       std::get<Collection<CapacitorLP>>(collections).elements())
  {
    const auto b = bus_index(cap.capacitor().bus);
    if (b
        && std::ranges::any_of(
            stages, [&](const StageLP& st) { return cap.is_active(st); }))
    {
      // Q = q_step·n·w, n ≥ 0: a bank injects, a reactor (q_step < 0)
      // absorbs.
      const double step = cap.capacitor().q_step.value_or(1.0);
      mark_q_range(q[*b], std::min(step, 0.0), std::max(step, 0.0));
    }
  }
  for (const auto& line : std::get<Collection<LineLP>>(collections).elements())
  {
    const auto a = bus_index(line.line().bus_a);
    const auto b = bus_index(line.line().bus_b);
    if (!a || !b) {
      continue;
    }
    for (const auto& stage : stages) {
      if (!line.is_active(stage)) {
        continue;
      }
      // Line charging (b/2)·w at both ends (`Line::shunt_q`).
      const double ch = line.line().shunt_q.value_or(0.0);
      for (const auto e : {*a, *b}) {
        mark_q_range(q[e], std::min(ch, 0.0), std::max(ch, 0.0));
      }
      // Booked reactive losses: a fixed withdrawal of that sign.
      for (const auto& block : stage.blocks()) {
        const auto qa = line.param_ldf_qloss_a(stage.uid(), block.uid());
        const auto qb = line.param_ldf_qloss_b(stage.uid(), block.uid());
        const double va = qa && std::isfinite(*qa) ? *qa : 0.0;
        const double vb = qb && std::isfinite(*qb) ? *qb : 0.0;
        mark_q_range(q[*a], std::min(-va, 0.0), std::max(-va, 0.0));
        mark_q_range(q[*b], std::min(-vb, 0.0), std::max(-vb, 0.0));
      }
    }
  }
  std::vector<line_direction::Edge> qedges(edges.begin(), edges.end());
  for (auto& e : qedges) {
    e.kvl_coupled = false;
  }
  return line_direction::classify(q, qedges);
}

/// Radial-line detection behind ``model_options.line_direction_mode`` and
/// ``Line.flow_direction = "auto"`` (see ``line_direction.hpp``).  Runs
/// once per SystemLP over the union of the phase's stages and returns
/// the per-line decisions for ``SystemContext``.  Empty (no detection,
/// today's LP) when the mode is ``off`` and no line asks for ``auto``.
[[nodiscard]] flat_map<Uid, line_direction::LineDecision>
compute_line_decisions(const auto& collections,
                       const System& system,
                       const PhaseLP& phase,
                       const PlanningOptionsLP& opts)
{
  using line_direction::Verdict;
  flat_map<Uid, line_direction::LineDecision> decisions;

  const auto mode = opts.line_direction_mode();
  const auto& lines = std::get<Collection<LineLP>>(collections);
  const bool any_auto = std::ranges::any_of(
      lines.elements(),
      [](const LineLP& l)
      {
        return l.line().flow_direction_enum() == LineFlowDirection::automatic;
      });
  if (mode == LineDirectionMode::off && !any_auto) {
    return decisions;
  }

  const auto& buses = std::get<Collection<BusLP>>(collections);
  const auto n_buses = buses.elements().size();
  const auto bus_index = [&](const SingleId& sid) -> std::optional<std::size_t>
  {
    try {
      return static_cast<std::size_t>(buses.element_index(BusLPSId {sid}));
    } catch (const std::out_of_range&) {
      return std::nullopt;
    }
  };
  const auto& stages = phase.stages();

  // ── Injection-sign classes per bus ─────────────────────────────────
  std::vector<line_direction::BusInjection> inj(n_buses);
  for (const auto& gen :
       std::get<Collection<GeneratorLP>>(collections).elements())
  {
    const auto b = bus_index(gen.generator().bus);
    if (!b) {
      continue;
    }
    bool active = false;
    bool can_inject = gen.generator().expcap.has_value()
        || gen.generator().expmod.has_value();
    bool negative = false;
    for (const auto& stage : stages) {
      if (!gen.is_active(stage)) {
        continue;
      }
      active = true;
      for (const auto& block : stage.blocks()) {
        const auto pmax = gen.param_pmax(stage.uid(), block.uid());
        const auto pmin = gen.param_pmin(stage.uid(), block.uid());
        if (!pmax || *pmax > 0.0) {
          can_inject = true;
        }
        if (pmin && *pmin < 0.0) {
          negative = true;
        }
      }
    }
    if (!active) {
      continue;
    }
    if (negative) {
      inj[*b].both = true;
    } else if (can_inject) {
      inj[*b].inject = true;
    }
  }
  for (const auto& dem : std::get<Collection<DemandLP>>(collections).elements())
  {
    const auto b = bus_index(dem.demand().bus);
    if (b
        && std::ranges::any_of(
            stages, [&](const StageLP& st) { return dem.is_active(st); }))
    {
      inj[*b].withdraw = true;  // served load is always >= 0
    }
  }
  for (const auto& comp : system.gas_compressor_array) {
    if (comp.bus) {
      if (const auto b = bus_index(*comp.bus)) {
        inj[*b].withdraw = true;  // electric compressor drive
      }
    }
  }
  for (const auto& conv : system.carrier_converter_array) {
    const auto mark = [&](Carrier carrier, const OptSingleId& node)
    {
      if (carrier == Carrier::Electric && node) {
        if (const auto b = bus_index(*node)) {
          inj[*b].both = true;  // either side of the balance
        }
      }
    };
    mark(conv.from_carrier, conv.from_node);
    mark(conv.to_carrier, conv.to_node);
  }
  for (const auto& proc : system.carrier_process_array) {
    const auto mark = [&](const ProcessFlow& flow, bool output)
    {
      if (flow.node_carrier == Carrier::Electric) {
        if (const auto b = bus_index(flow.node)) {
          (output ? inj[*b].inject : inj[*b].withdraw) = true;
        }
      }
    };
    for (const auto& flow : proc.inputs) {
      mark(flow, false);
    }
    for (const auto& flow : proc.outputs) {
      mark(flow, true);
    }
  }

  // ── Transport multigraph: every line active in some phase stage ───
  const bool kvl_active = !opts.use_single_bus() && opts.use_kirchhoff();
  std::vector<line_direction::Edge> edges;
  std::vector<std::size_t> edge_line;  // edge → index in `lines`
  for (const auto& [li, line] : enumerate(lines.elements())) {
    if (line.is_loop()) {
      continue;
    }
    bool active = false;
    bool coupled = kvl_active;
    for (const auto& stage : stages) {
      if (!line.is_active(stage)) {
        continue;
      }
      active = true;
      const auto x = line.param_reactance(stage.uid());
      if (line.kvl_kind(stage.uid(), opts) != LineKvlKind::ac
          || x.value_or(0.0) <= 0.0)
      {
        coupled = false;
      }
    }
    const auto a = bus_index(line.line().bus_a);
    const auto b = bus_index(line.line().bus_b);
    if (!active || !a || !b) {
      continue;
    }
    edges.push_back({.bus_a = *a, .bus_b = *b, .kvl_coupled = coupled});
    edge_line.push_back(static_cast<std::size_t>(li));
  }
  const auto classes = line_direction::classify(inj, edges);

  // ── Reactive-sign classes per bus (LinDistFlow `qflow`) ────────────
  // Same certificate on the Q balance: every element that enters a
  // bus's reactive balance is classed by the sign of its Q injection
  // over the phase.  Batteries, converters and processes have no Q
  // term (no class).  A bus outside the LinDistFlow zone has no Q
  // balance: `both` (its boundary Q is free).  Parallel circuits are
  // never Q-certified (no KVL tie between their reactive flows).
  const auto q_skip = ldf_q_direction_skip(opts);
  std::vector<line_direction::LineClass> q_classes;
  if (opts.use_lindistflow() && q_skip.empty()) {
    q_classes = classify_reactive(collections, phase, opts, bus_index, edges);
  }

  // ── Protected lines: user-constraint refs and switchable lines ────
  line_direction::ElementRefs line_refs;
  const auto scan = [&](const auto& ucs)
  {
    for (const auto& uc : ucs) {
      line_direction::collect_element_refs(uc.expression, "line", line_refs);
    }
  };
  scan(system.user_constraint_array);
  for (const auto& um : system.user_model_array) {
    scan(um.constraint_array);
  }
  // A line is referenced when an id equals its name, `uid:<uid>` or
  // `<uid>`.  The uid forms are decoded once per id (an id counts as a
  // uid only in the exact text `std::format` gives the uid, as before)
  // instead of formatting two strings per line.
  const std::unordered_set<std::string> ref_names(line_refs.ids.begin(),
                                                  line_refs.ids.end());
  std::unordered_set<Uid> ref_uids;
  for (const std::string_view id : line_refs.ids) {
    const auto digits = id.starts_with("uid:") ? id.substr(4) : id;
    Uid val {};
    const auto [ptr, ec] =
        std::from_chars(digits.data(), digits.data() + digits.size(), val);
    if (ec == std::errc {} && ptr == digits.data() + digits.size()
        && std::format("{}", val) == digits)
    {
      ref_uids.insert(val);
    }
  }
  const auto referenced = [&ref_names, &ref_uids](const auto& elem)
  {
    return (!ref_uids.empty() && ref_uids.contains(elem.uid))
        || (!ref_names.empty() && ref_names.contains(elem.name));
  };
  std::unordered_set<Uid> switchable;
  for (const auto& lc : system.line_commitment_array) {
    if (const auto* uid = std::get_if<Uid>(&lc.line)) {
      switchable.insert(*uid);
    } else if (const auto* name = std::get_if<Name>(&lc.line)) {
      for (const auto& line : lines.elements()) {
        if (line.line().name == *name) {
          switchable.insert(line.uid());
        }
      }
    }
  }

  std::size_t n_applied = 0;
  std::size_t n_protected = 0;
  std::size_t n_kept_ldf = 0;
  std::size_t n_q_applied = 0;
  const bool use_ldf = opts.use_lindistflow();
  for (const auto& [ei, lc] : enumerate(classes)) {
    const auto& line = lines.elements()[edge_line[ei]];
    const auto& raw = line.line();
    const auto field = raw.flow_direction_enum();
    const bool wants = field == LineFlowDirection::automatic
        || (!field && mode == LineDirectionMode::structural);
    const bool is_protected =
        line_refs.all || referenced(raw) || switchable.contains(raw.uid);
    // Reactive direction: independent of the active one (an explicit
    // `flow_direction` is P-only), same protection rules.
    if (!q_classes.empty() && !is_protected && !raw.switchable.value_or(false)
        && (field == LineFlowDirection::automatic
            || mode == LineDirectionMode::structural))
    {
      const auto qv = q_classes[ei].verdict;
      if (q_classes[ei].radial && (qv == Verdict::ab || qv == Verdict::ba)) {
        ++n_q_applied;
        decisions[raw.uid].q_verdict = qv;
      }
    }
    if (lc.radial) {
      SPDLOG_DEBUG(
          "line_direction: line '{}' (uid {}) radial: {} (side_a={}, "
          "side_b={}){}",
          raw.name,
          raw.uid,
          line_direction::verdict_name(lc.verdict),
          static_cast<int>(lc.side_a),
          static_cast<int>(lc.side_b),
          is_protected ? " [protected]" : "");
    }
    if (!wants || !lc.radial) {
      continue;
    }
    if (is_protected) {
      ++n_protected;
      continue;
    }
    // LinDistFlow: a dead-end line carries no active flow but still
    // carries reactive flow (bus shunt_q, line charging, reactive
    // generators) and couples the squared voltages of its ends, so it
    // is kept (dropping it leaves `B_n w_n = 0` on the cut-off bus:
    // infeasible).  One-way lines stay valid: only the active flow is
    // restricted, the reactive flow `qflow` stays free.
    if (lc.verdict == Verdict::dead_end && use_ldf) {
      ++n_kept_ldf;
      continue;
    }
    if (lc.verdict != Verdict::both) {
      ++n_applied;
      decisions[raw.uid].verdict = lc.verdict;
    }
  }

  // One INFO summary per phase (SystemLPs of other scenes repeat it).
  static std::mutex logged_mutex;
  static std::unordered_set<Uid> logged_phases;
  bool first = false;
  {
    const std::scoped_lock lock(logged_mutex);
    first = logged_phases.insert(phase.uid()).second;
  }
  if (!first && !log_enabled(spdlog::level::debug)) {
    return decisions;
  }
  const auto sum = line_direction::summarize(classes);
  std::string q_note;
  if (!use_ldf) {
    q_note = " (not lindistflow)";
  } else if (!q_skip.empty()) {
    q_note = std::format(" (off: {})", q_skip);
  }
  const auto msg = std::format(
      "line_direction ({}): phase {}: {} lines, {} radial ({} one-way, {} "
      "dead-end, {} mixed); applied {} line(s), {} protected, {} dead-end "
      "kept (lindistflow); reactive: {} radial one-way, applied {}{}",
      enum_name(mode),
      phase.uid(),
      sum.lines,
      sum.radial,
      sum.one_way,
      sum.dead_end,
      sum.mixed,
      n_applied,
      n_protected,
      n_kept_ldf,
      q_classes.empty() ? 0 : line_direction::summarize(q_classes).one_way,
      n_q_applied,
      q_note);
  if (first) {
    SPDLOG_INFO("{}", msg);
  } else {
    SPDLOG_DEBUG("{}", msg);
  }
  return decisions;
}

}  // namespace

namespace gtopt
{
// Process-wide instrumentation for `SystemLP::write_out`.  Updated from
// every cell's write path (parallel under the cell pool) and read once
// at the end of the run by the LP runner.  See
// `SystemLP::total_write_ms` (header) for the rationale and the wall
// vs. cumulative-wall semantics.  The accumulators must outlive every
// SystemLP instance (low_memory mode tears cells down before the final
// report), so they are process-wide function-local statics exposed via
// accessors rather than mutable namespace-scope globals.  Defined inside
// `namespace gtopt` (not in the file-anonymous namespace at the top of
// this TU) so the `SystemLP::write_out` body — which lives here — and
// the static-getter implementations at the bottom of the file can reach
// the same storage.
namespace
{
std::atomic<double>& write_out_total_ms_counter() noexcept
{
  static std::atomic<double> total_ms {0.0};
  return total_ms;
}

std::atomic<std::size_t>& write_out_cells_counter() noexcept
{
  static std::atomic<std::size_t> cells {0};
  return cells;
}

/// Cumulative per-cell wall of the `write_out` stages: [0] collection
/// rebuild (throw-away flatten), [1] element visit (`add_to_output`),
/// [2] `OutputContext::write` (table build + file write; under
/// `per_scene` the files are written later, by the sink).
std::array<std::atomic<double>, 3>& write_out_stage_ms() noexcept
{
  static std::array<std::atomic<double>, 3> stages {};
  return stages;
}

/// `output_plan = capture` counters: [0] cells captured with a usable
/// plan, [1] cells written by replay, [2] cells that fell back to the
/// rebuild, [3] summed plan bytes in RAM at capture, [4] summed plan bytes
/// spilled to disk (`output_plan_storage = disk`), [5] / [6] collection
/// drops that kept types the plan cannot replay / the summed approximate
/// bytes of those kept types (count x sizeof + element heap).
std::array<std::atomic<std::size_t>, 7>& output_plan_counters() noexcept
{
  static std::array<std::atomic<std::size_t>, 7> counters {};
  return counters;
}

/// Collection accounting: [0] cells keeping the aperture-updatable types
/// resident, [1] their summed approximate bytes, [2] collection rebuilds
/// (`rebuild_collections_if_needed` that actually re-created the tuple),
/// [3] / [4] packed aperture state bytes in RAM / on disk
/// (`aperture_resident_storage`).
std::array<std::atomic<std::size_t>, 5>& collection_counters() noexcept
{
  static std::array<std::atomic<std::size_t>, 5> counters {};
  return counters;
}
}  // namespace

void SystemLP::create_lp(const LpMatrixOptions& flat_opts_in)
{
  // Merge the planning-level `options.lp_matrix_options` (equilibration,
  // Ruiz knobs, validation, ...) under the caller's explicit fields and
  // apply the topology-dependent equilibration default — the same
  // resolution for the production runner, cascade levels, aperture
  // systems and directly constructed PlanningLP/SystemLP (unit tests).
  auto flat_opts =
      system_context().options().resolve_lp_matrix_options(flat_opts_in);
  // Inject scale_objective from planning options if not already set,
  // so that flatten() applies the global objective divisor.
  if (flat_opts.scale_objective == 1.0) {
    flat_opts.scale_objective = system_context().options().scale_objective();
  }
  // Likewise honor the planning-level solver pin when the caller passed
  // no explicit solver (direct SystemLP construction, e.g. tests and
  // embedders) — mirrors the create_systems resolution order:
  // caller flat_opts → planning pin → SolverRegistry::default_solver().
  if (flat_opts.solver_name.empty()) {
    flat_opts.solver_name = system_context().options().lp_solver_name();
  }
  // create_linear_interface owns the snapshot installation: it either
  // load_flats + save_snapshots eagerly (low_memory off) or installs the
  // flat LP as a deferred snapshot via defer_initial_load (otherwise).
  if (!system().operation_table_array.empty()) {
    m_operation_runner_ = std::make_unique<OperationRunner>(system());
  }
  auto [li, fp, cvar] = create_linear_interface(collections(),
                                                system_context(),
                                                phase(),
                                                scene(),
                                                flat_opts,
                                                m_operation_runner_.get());
  m_linear_interface_ = std::move(li);
  apply_solution_cache_storage();
  m_fingerprint_ = std::move(fp);
  m_cvar_layout_ = std::move(cvar);
  m_fingerprint_was_set_ = true;
  // Sort this cell's integer-variable registrations into the registry
  // map now, in the building thread, so readers of the built cell (cut
  // audits, output, other threads) only ever see the sorted map.
  system_context().simulation().finalize_integer_variables(
      scene().index(), phase().index(), kind());
}

void SystemLP::clear_disposable_collections()
{
  // No-op under `LowMemoryMode::off` unless the build opted in
  // (`drop_disposable_collections`, SDDP / cascade) — monolithic keeps
  // the collections live for its post-solve readers.
  if (!collections_droppable()) {
    return;
  }
  // No-op when collections are already empty (e.g. rebuild path that
  // hasn't repopulated yet) — guards against silently signalling
  // "built" when the move-assign is a no-no-op.
  if (!m_collections_built_) {
    return;
  }

  // `output_plan = capture`: a disposable type whose output the plan
  // cannot replay stays resident (visited live at write-out).
  OutputPlan* plan = m_output_plan_ != nullptr && m_output_plan_->usable
      ? m_output_plan_.get()
      : nullptr;
  const bool keep_aperture = aperture_types_resident();
  std::size_t plan_kept_bytes = 0;
  [&]<std::size_t... I>(std::index_sequence<I...> /*seq*/)
  {
    const auto try_clear =
        [&]<std::size_t J>(std::integral_constant<std::size_t, J> /*j*/)
    {
      using CollT = std::tuple_element_t<J, collections_t>;
      using ElementT = CollT::value_type;
      if constexpr (!HasUpdateLP<ElementT>) {
        if (plan != nullptr && !plan->types[J].planned) {
          // Kept for the write-out: counted, so the cost of the plan
          // shows next to its own bytes ("Resident after LP build").
          const auto& elements = std::get<J>(m_collections_).elements();
          plan_kept_bytes += elements.size() * sizeof(ElementT);
          if constexpr (HasApproxHeapBytes<ElementT>) {
            for (const auto& e : elements) {
              plan_kept_bytes += e.approx_heap_bytes();
            }
          }
          return;
        }
        // `aperture_resident_collections`: the types an aperture step
        // updates stay resident (no per-visit rebuild in the backward
        // aperture pass).
        if constexpr (HasUpdateAperture<ElementT>) {
          if (keep_aperture) {
            return;
          }
        }
        // Inflow-driven bound rules are re-applied right after the
        // aperture visit (`apply_inflow_bound_rules`): an element
        // carrying one is aperture-updatable too.  Kept only when a rule
        // exists, so rule-free cases keep their memory footprint.
        if constexpr (HasInflowRuleUpdate<ElementT>) {
          if (keep_aperture
              && std::ranges::any_of(std::get<J>(m_collections_).elements(),
                                     &ElementT::has_inflow_rule))
          {
            return;
          }
        }
        std::get<J>(m_collections_) = CollT {};
      }
    };
    (try_clear(std::integral_constant<std::size_t, I> {}), ...);
  }(std::make_index_sequence<std::tuple_size_v<collections_t>> {});

  // Counted once per plan: the aperture / forward re-drops of the same
  // cell keep the same types, which never left memory.
  if (plan != nullptr && !plan->kept_counted) {
    plan->kept_counted = true;
    auto& counters = output_plan_counters();
    counters[5].fetch_add(1, std::memory_order_relaxed);
    counters[6].fetch_add(plan_kept_bytes, std::memory_order_relaxed);
  }

  // `aperture_resident_storage = compressed | disk`: the kept aperture
  // types hold their index state packed, not as live maps.
  if (keep_aperture && aperture_storage() != ResidentStorage::memory) {
    pack_aperture_state();
  }

  // The drop deliberately keeps `m_collections_built_` = true.  Reasoning:
  //  - The resident collections (HasUpdateLP) ARE still fully populated;
  //    production paths that walk only those types (every update_lp call)
  //    must NOT trigger a rebuild.
  //  - Code paths that need the disposable types alive (write_out) check
  //    `m_disposable_collections_built_` and trigger a full rebuild via
  //    `rebuild_collections_if_needed()` if false.
  m_disposable_collections_built_ = false;
}

void SystemLP::drop_for_write_out_done() noexcept
{
  // The output plan serves one write; nothing reads it afterwards.
  m_output_plan_.reset();
  // No-op under `LowMemoryMode::off` — the caller's invariant under
  // off is "backend stays live, collections stay live", and the
  // SDDP/cascade paths that drive off mode rely on it.  Also no-op
  // on the "off" path because there's no per-cell memory pressure
  // there to recover.
  if (m_flat_opts_.low_memory_mode == LowMemoryMode::off) {
    return;
  }

  // Drop the entire collection tuple — strictly more aggressive than
  // `clear_disposable_collections()` because we also empty the
  // HasUpdateLP types that the disposable variant preserves for
  // `update_lp_for_phase`.  On the write_out-done path that future
  // update will never happen, so the wrappers are pure waste.
  //
  // Use `std::apply` to walk every Collection<T> in the tuple and
  // move-assign an empty Collection of the same type, freeing both
  // the element vector and its capacity.
  try {
    std::apply(
        [](auto&... colls)
        {
          const auto drop = [](auto& coll) noexcept
          {
            using CollT = std::remove_cvref_t<decltype(coll)>;
            coll = CollT {};
          };
          (drop(colls), ...);
        },
        m_collections_);
  } catch (...) {
    // `noexcept` contract — Collection move-assign is itself nothrow
    // on every used type, but defend against future changes that
    // could throw (e.g. allocator-aware move).  Best-effort: continue.
  }
  m_collections_built_ = false;
  m_disposable_collections_built_ = false;

  // Drop the cut replay journal.  On recovery hot-starts this is
  // typically the largest residue per cell — see
  // `LinearInterface::clear_replay` doc.
  m_linear_interface_.clear_replay();

  // Drop the cached primal/dual/reduced-cost vectors.  After
  // `write_out()` ran, downstream code reads only the parquet on
  // disk; no consumer needs `get_col_sol()` etc. on this cell.
  m_linear_interface_.drop_cached_primal_only();

  // Snapshot may already have been cleared by the caller's
  // `clear_snapshot()`, but be idempotent — `clear()` on an empty
  // holder is a no-op assignment.
  m_linear_interface_.clear_snapshot();
}

void SystemLP::clear_collections_for_eviction() noexcept
{
  // Memory-limited eviction: drop the ENTIRE collection tuple (both the
  // disposable types AND the HasUpdateLP types) while leaving the
  // LinearInterface's compressed snapshot + replay journal intact, so the
  // cell can still reconstruct its backend and replay cuts.  This is the
  // lever that bounds the compress-mode floor — the kept HasUpdateLP
  // wrappers are ~the entire ~25 MB/cell resident state, and keeping them
  // for all `num_cells` is what pinned RSS at ~num_cells × per-cell.
  //
  // Differs from `clear_disposable_collections()` (drops only disposables,
  // keeps HasUpdateLP for `update_lp`) and from `drop_for_write_out_done()`
  // (also tears down snapshot/replay/cache — for cells that will NEVER be
  // touched again).  Here the cell WILL be touched again: `update_lp()` and
  // the other collection readers call `rebuild_collections_if_needed()`,
  // which re-creates the full tuple from the shared `System` on demand.
  //
  // No-op under `off` (collections must stay live) and when already empty.
  if (m_flat_opts_.low_memory_mode == LowMemoryMode::off) {
    return;
  }
  if (!m_collections_built_) {
    return;
  }
  try {
    std::apply(
        [](auto&... colls)
        {
          const auto drop = [](auto& coll) noexcept
          {
            using CollT = std::remove_cvref_t<decltype(coll)>;
            coll = CollT {};
          };
          (drop(colls), ...);
        },
        m_collections_);
  } catch (...) {
    // Collection move-assign is nothrow on every used type; defend
    // against future allocator-aware changes.  Best-effort.
  }
  discard_aperture_state();
  m_collections_built_ = false;
  m_disposable_collections_built_ = false;
}

void SystemLP::rebuild_collections_if_needed()
{
  // Skips for `off`: collections are never dropped under off mode.
  // Fires under compress mode: `release_backend()` dropped the
  // disposable XLP types and we need their per-element col indices
  // repopulated before `visit_elements(collections())` can emit
  // meaningful output.  The flatten here is throw-away — it leaves
  // the solver backend untouched so the Phase-2a cached primal/dual
  // still serves `OutputContext`'s value reads, without losing
  // `is_optimal()` to a freshly-loaded-but-unsolved backend.
  //
  // Two-flag gate: triggers if either the full collection set is
  // unbuilt OR the disposable types are dropped (compress mode after
  // `clear_disposable_collections`).  The flatten replays add_to_lp
  // on the freshly-recreated disposable elements; the HasUpdateLP
  // types' state is overwritten too but they receive identical
  // content from the same System data, so `update_lp`'s post-flatten
  // iteration sees the same indices.
  if (!collections_droppable()) {
    return;
  }
  if (m_collections_built_ && m_disposable_collections_built_) {
    return;
  }
  collection_counters()[2].fetch_add(1, std::memory_order_relaxed);

  discard_aperture_state();
  create_collections(m_system_context_, system(), m_collections_);
  m_collections_built_ = true;
  m_disposable_collections_built_ = true;
  m_system_context_.rebind_system(*this);

  auto flat_opts = m_flat_opts_;
  if (flat_opts.scale_objective == 1.0) {
    flat_opts.scale_objective = system_context().options().scale_objective();
  }
  // The fingerprint was captured during the initial flatten inside
  // `create_lp`; recomputing it would be wasted work.  Also skip
  // LP-name maps — no caller of this rebuild needs them and producing
  // them would waste allocations.
  flat_opts.compute_fingerprint = false;

  // ── Throwaway-rebuild override (2026-05-16) ─────────────────────────
  //
  // The flatten produced here is DISCARDED (`(void)
  // flatten_from_collections(...)` below) — we only consume the
  // `add_to_lp` side effects that repopulate the XLP wrappers' col /
  // row indices inside `m_collections_`.  Every other heavyweight
  // step in `flatten()` is wasted work on this path:
  //
  //   * Ruiz / row-max equilibration computes scaling factors that
  //     the discarded CSC arrays were going to carry.  We don't need
  //     them — kill the entire equilibration pass.
  //   * `compute_stats` builds per-row-type min/max/ratio statistics
  //     for the `LP_QUALITY` log.  Already emitted at solve time —
  //     re-emitting on the write-out rebuild path doubles the cost
  //     and clutters the log.
  //   * Label-string assembly (`col_with_names` / `row_with_names`
  //     and the two `*_name_map` variants) materialises every column
  //     and row label.  No consumer of this rebuild reads them; the
  //     parquet output uses `Id`-based identifiers, not LP labels.
  //   * `scale_objective` divides every objective coefficient by
  //     the global scale factor — pure CPU since the result is
  //     discarded.  Force to 1.0.
  //   * `validation` checks every coefficient / bound / RHS against
  //     LP-quality thresholds and emits spdlog::warn lines.  Already
  //     emitted at solve time; re-firing them on rebuild spams the
  //     log and burns CPU.
  //
  // Profile on the large hydrothermal case cascade: this slice was 30-50% of
  // the per-cell write-out wall time under `low_memory=compress`.  The
  // overrides below collapse it to little more than a tight
  // `add_to_lp` walk over the elements.
  flat_opts.equilibration_method = LpEquilibrationMethod::none;
  flat_opts.compute_stats = OptBool {false};
  flat_opts.col_with_names = false;
  flat_opts.row_with_names = false;
  flat_opts.col_with_name_map = false;
  flat_opts.row_with_name_map = false;
  flat_opts.scale_objective = 1.0;
  flat_opts.validation.enable = OptBool {false};
  // The CSC matrix produced by `lp.flatten()` is discarded immediately
  // below — only the `add_to_lp` side effects on the XLP wrappers
  // matter.  Bypass the entire flatten body (two CSC passes, row /
  // col bound scans, label materialisation, equilibration) for a
  // 5–10× speedup on the per-cell rebuild slice.
  flat_opts.skip_matrix_build = true;

  // Silence SystemContext registrations (state variables, integer
  // variables, deferred cross-phase links) on this pass.  They were
  // populated during the original flatten and every col/row index is
  // deterministic, so re-running them would be wasted work (and for
  // `defer_state_link` would silently duplicate cross-phase links).
  //
  // EXCEPT the per-cell AMPL variable/metadata registry: the production
  // solve path frees it after the initial flatten
  // (`release_ampl_after_flatten` → `SimulationLP::release_ampl_cell`),
  // and this rebuild re-runs `UserConstraintLP::add_to_lp`, which
  // resolves element columns through that registry.  Replay it so user
  // constraints referencing `generator('g').generation` (etc.) still
  // resolve under `low_memory=compress` (SDDP / cascade / write_out) —
  // otherwise they fail with "unknown attribute".  The col indices are
  // deterministic, so replaying when the registry was NOT released just
  // overwrites with identical entries.
  struct SilentFlattenPassGuard
  {
    SystemContext& ctx;
    SilentFlattenPassGuard(const SilentFlattenPassGuard&) = delete;
    SilentFlattenPassGuard& operator=(const SilentFlattenPassGuard&) = delete;
    SilentFlattenPassGuard(SilentFlattenPassGuard&&) = delete;
    SilentFlattenPassGuard& operator=(SilentFlattenPassGuard&&) = delete;
    explicit SilentFlattenPassGuard(SystemContext& c)
        : ctx(c)
    {
      ctx.set_silent_flatten_pass(/*v=*/true);
      ctx.set_replay_ampl_registry(/*v=*/true);
    }
    ~SilentFlattenPassGuard()
    {
      ctx.set_silent_flatten_pass(/*v=*/false);
      ctx.set_replay_ampl_registry(/*v=*/false);
    }
  } const guard {system_context()};

  // Discard the produced FlatLinearProblem; we only care about the
  // `add_to_lp` side effects on the XLP wrappers inside
  // `m_collections_`.  The solver backend is untouched.
  (void)flatten_from_collections(collections(),
                                 system_context(),
                                 phase(),
                                 scene(),
                                 flat_opts,
                                 m_linear_interface_.infinity());
}

void SystemLP::ensure_lp_built()
{
  // Pure backend reconstruct — do NOT run a shadow flatten here.
  // A full flatten allocates hundreds of MB per cell (copy of the
  // entire LP matrix in the local LinearProblem builder); calling it
  // from `ensure_lp_built()` meant every forward/backward phase solve
  // under compress mode did one — tens of thousands of flattens per
  // run.  jemalloc retains that heap for reuse, keeping RSS elevated
  // (~40% of system RAM on the large hydrothermal case) even though logically
  // the memory is freed.
  //
  // Collections are only needed by callers that read
  // `sys.collections()` — `SystemLP::write_out` and the backward-pass
  // aperture bound-update loop in `sddp_aperture.cpp`.  Those call
  // sites invoke `rebuild_collections_if_needed()` themselves.
  m_linear_interface_.ensure_backend();
}

SystemLP::SystemLP(const System& system,
                   SimulationLP& simulation,
                   PhaseLP phase,
                   SceneLP scene,
                   LpMatrixOptions flat_opts,
                   SystemKind kind)
    : m_system_(system)
    , m_system_context_(simulation, *this, kind)
    , m_phase_(std::move(phase))
    , m_scene_(std::move(scene))
    // Placeholder interface until create_linear_interface() assigns the
    // real one: give it the requested solver (initialised before
    // m_flat_opts_ takes flat_opts), so an empty default does not
    // resolve the priority solver (cplex > highs > ...) and dlopen /
    // instantiate a backend the run never uses.
    , m_linear_interface_(flat_opts.solver_name)
    , m_flat_opts_(std::move(flat_opts))
{
  // Enable the per-cell AMPL variable registry when user constraints
  // need to resolve element columns.  Without user constraints the
  // map stays empty, saving allocation/hashing overhead.
  if (!system.user_constraint_array.empty()
      || reads_previous_solution(system.operation_table_array))
  {
    simulation.set_need_ampl_variables(/*v=*/true);
  }

  // Populate the SimulationLP-wide AMPL element-name and compound
  // registries exactly once, before any per-(scene, phase) build runs.
  // The std::call_once flag is owned by SimulationLP, so this works
  // both under PlanningLP's parallel scene loop (only the first SystemLP
  // built actually does the work; the rest pass through) and for tests
  // that build a single SimulationLP/SystemLP pair directly.
  std::call_once(simulation.ampl_registry_flag(),
                 [&] { register_all_ampl_element_names(simulation, system); });

  if (options().use_single_bus()) {
    const auto& buses = system.bus_array;
    if (!buses.empty()) {
      m_single_bus_id_.emplace(buses.front().uid);
    }
  }

  // Populate collections eagerly.  m_collections_ must be assigned
  // in-place so each sub-collection is visible to
  // `InputContext::element_index` as soon as it is built, allowing
  // later collections (e.g. ReserveProvisionLP) to look up earlier
  // ones (e.g. GeneratorLP) without accessing uninitialized memory.
  create_collections(m_system_context_, system, m_collections_);
  m_collections_built_ = true;
  m_disposable_collections_built_ = true;
  // LinDistFlow islands without a voltage source
  // (``ldf_isolated_bus_mode = drop``) — computed once here, read by
  // BusLP on every (re)flatten.
  m_system_context_.set_ldf_isolated_buses(compute_ldf_isolated_buses(
      system,
      m_system_context_.options(),
      m_phase_.index() == PhaseIndex {0} && m_scene_.index() == SceneIndex {0}
          && kind == SystemKind::forward));
  // Structural line directions (``line_direction_mode``) — computed once
  // here, read by LineLP / KVL on every (re)flatten.
  m_system_context_.set_line_decisions(compute_line_decisions(
      m_collections_, system, m_phase_, m_system_context_.options()));
  create_lp(m_flat_opts_);
  // Every collection is alive only here: the drop below and every later
  // release / eviction leave the plan in place, with the column indices of
  // the one build.
  if (m_system_context_.kind() == SystemKind::forward
      && options().capture_demand_losses())
  {
    record_demand_loss_plan();
  }
  if (m_flat_opts_.low_memory_mode == LowMemoryMode::compress
      || (m_flat_opts_.low_memory_mode == LowMemoryMode::off
          && m_flat_opts_.drop_disposable_collections))
  {
    // `output_plan = capture`: record the write-out streams now, while
    // every collection is alive, so write_out never rebuilds them.
    // Unset (direct construction): the planning option, default capture
    // (`rebuild` under `low_memory = compress`).
    if (m_flat_opts_.output_plan.value_or(options().output_plan(
            m_flat_opts_.low_memory_mode, m_flat_opts_.memory_codec))
            == OutputPlanMode::capture
        && m_system_context_.kind() == SystemKind::forward
        && options().write_out().atoms != OutputFlags::none)
    {
      capture_output_plan();
    }
    // Per-element drop: keep HasUpdateLP collections alive (their
    // per-(scen, stg) state — `m_bound_states_`, `m_states_`,
    // `m_coeff_indices_` — must persist across SDDP iterations);
    // free the disposable (non-HasUpdateLP) element types whose only
    // role was to be visited during `add_to_lp` / `flatten`.  This replaces
    // the previous full `m_collections_ = collections_t{}` drop
    // that forced every cell to pay a full-rebuild cost on its
    // first `update_lp` call.
    //
    // `update_lp` no longer triggers `rebuild_collections_if_needed`
    // because its iteration only touches HasUpdateLP types, which
    // are alive.  `write_out` triggers the full rebuild via the
    // two-flag gate when it needs the disposable types.
    clear_disposable_collections();
    if (aperture_types_resident()) {
      account_aperture_resident_collections();
    }
  }
}

bool SystemLP::aperture_types_resident() const noexcept
{
  return m_flat_opts_.aperture_resident_collections.value_or(
      options().aperture_resident_collections());
}

ResidentStorage SystemLP::solution_cache_storage() const noexcept
{
  return m_flat_opts_.solution_cache_storage.value_or(
      options().solution_cache_storage(m_flat_opts_.low_memory_mode,
                                       m_flat_opts_.memory_codec));
}

void SystemLP::apply_solution_cache_storage() noexcept
{
  try {
    m_linear_interface_.set_solution_cache_storage(SolutionCacheStorage {
        .storage = solution_cache_storage(),
        .codec = m_flat_opts_.memory_codec,
        .checksum = m_flat_opts_.memory_checksum,
        .store = m_flat_opts_.spill_store,
        .key = std::format("solcache-s{}-p{}-k{}",
                           scene().uid(),
                           phase().uid(),
                           static_cast<int>(m_system_context_.kind())),
    });
  } catch (const std::exception& e) {
    // Restoring a parked cache failed (corruption / spill I/O): keep the
    // previous storage; the next read reports the error.
    try {
      SPDLOG_WARN("solution cache storage not changed: {}", e.what());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
      // logging is best effort
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // as above, without a message
  }
}

ResidentStorage SystemLP::aperture_storage() const noexcept
{
  return m_flat_opts_.aperture_resident_storage.value_or(
      options().aperture_resident_storage(m_flat_opts_.low_memory_mode,
                                          m_flat_opts_.memory_codec));
}

namespace
{
/// The element types whose aperture state `aperture_resident_storage`
/// packs: the aperture-updatable, disposable ones (`FlowLP`, profiles).
template<typename T>
concept HasPackableApertureState = HasUpdateAperture<T> && !HasUpdateLP<T>
    && requires(const T& c, T& m, StateWriter& w, StateReader& r) {
         c.write_aperture_state(w);
         m.read_aperture_state(r);
         m.free_aperture_state();
       };

template<typename Fn>
void for_each_aperture_state_element(SystemLP::collections_t& colls,
                                     const Fn& fn)
{
  std::apply(
      [&fn](auto&... cs)
      {
        const auto each = [&fn](auto& coll)
        {
          using ElementT = std::remove_cvref_t<decltype(coll)>::value_type;
          if constexpr (HasPackableApertureState<ElementT>) {
            std::ranges::for_each(coll.elements(), fn);
          }
        };
        (each(cs), ...);
      },
      colls);
}

/// The `System` input array an aperture-state element type is built
/// from (`create_collections`).  A new `HasPackableApertureState` type
/// must be added here: the shells are dropped while packed and rebuilt
/// from this array on `restore_aperture_state`.
template<typename ElementT>
[[nodiscard]] const auto& aperture_input_array(const System& sys) noexcept
{
  if constexpr (std::same_as<ElementT, FlowLP>) {
    return sys.flow_array;
  } else if constexpr (std::same_as<ElementT, GeneratorProfileLP>) {
    return sys.generator_profile_array;
  } else if constexpr (std::same_as<ElementT, DemandProfileLP>) {
    return sys.demand_profile_array;
  } else if constexpr (std::same_as<ElementT, CapacityProfileLP>) {
    return sys.capacity_profile_array;
  } else {
    static_assert(false,
                  "aperture_input_array: map the new packable aperture type "
                  "to its System array");
  }
}

/// Drop the element objects of every packable aperture type (the
/// collection and its capacity).
void drop_aperture_collections(SystemLP::collections_t& colls) noexcept
{
  std::apply(
      [](auto&... cs)
      {
        const auto drop = [](auto& coll) noexcept
        {
          using CollT = std::remove_cvref_t<decltype(coll)>;
          if constexpr (HasPackableApertureState<typename CollT::value_type>) {
            coll = CollT {};
          }
        };
        (drop(cs), ...);
      },
      colls);
}

/// Re-create the element objects of every packable aperture type from the
/// `System` input (their constructors only resolve schedules through the
/// shared arrow index; the `add_to_lp` state comes from the packed copy).
void make_aperture_collections(const SystemContext& system_context,
                               const System& sys,
                               SystemLP::collections_t& colls)
{
  InputContext ic(system_context);
  std::apply(
      [&](auto&... cs)
      {
        const auto make = [&](auto& coll)
        {
          using CollT = std::remove_cvref_t<decltype(coll)>;
          using ElementT = CollT::value_type;
          if constexpr (HasPackableApertureState<ElementT>) {
            coll = make_collection<ElementT>(
                ic, aperture_input_array<ElementT>(sys));
          }
        };
        (make(cs), ...);
      },
      colls);
}
}  // namespace

void SystemLP::pack_aperture_state()
{
  if (m_aperture_state_freed_) {
    return;
  }
  if (!m_aperture_state_packed_) {
    StateWriter w;
    for_each_aperture_state_element(
        m_collections_, [&w](const auto& e) { e.write_aperture_state(w); });
    m_aperture_state_ = pack_state(
        w.bytes(),
        aperture_storage(),
        m_flat_opts_.memory_codec,
        m_flat_opts_.memory_checksum,
        m_flat_opts_.spill_store,
        std::format("aperture-s{}-p{}", scene().uid(), phase().uid()));
    m_aperture_state_packed_ = true;
    auto& counters = collection_counters();
    counters[3].fetch_add(m_aperture_state_.ram_bytes,
                          std::memory_order_relaxed);
    counters[4].fetch_add(m_aperture_state_.disk_bytes,
                          std::memory_order_relaxed);
  }
  // The element objects themselves go too, not only their index maps:
  // on CEN the 895 `FlowLP` shells (824 B each) were ~0.7 MB per cell,
  // 760 MiB on 1080 cells, all "live" next to 8.7 MiB packed.
  drop_aperture_collections(m_collections_);
  m_aperture_state_freed_ = true;
}

void SystemLP::restore_aperture_state()
{
  if (!m_aperture_state_freed_) {
    return;
  }
  const auto raw = m_aperture_state_.bytes();
  make_aperture_collections(m_system_context_, system(), m_collections_);
  try {
    StateReader r {raw};
    for_each_aperture_state_element(
        m_collections_, [&r](auto& e) { e.read_aperture_state(r); });
    if (!r.done()) {
      throw std::runtime_error(
          std::format("scene {} phase {}: aperture state buffer has trailing "
                      "bytes (element set changed?)",
                      scene().uid(),
                      phase().uid()));
    }
  } catch (...) {
    // Never leave half-restored elements behind: the cell stays packed.
    drop_aperture_collections(m_collections_);
    throw;
  }
  m_aperture_state_freed_ = false;
}

void SystemLP::release_aperture_state() noexcept
{
  if (!m_aperture_state_packed_ || m_aperture_state_freed_
      || !m_collections_built_)
  {
    return;
  }
  drop_aperture_collections(m_collections_);
  m_aperture_state_freed_ = true;
}

void SystemLP::discard_aperture_state() noexcept
{
  m_aperture_state_ = PackedState {};
  m_aperture_state_packed_ = false;
  m_aperture_state_freed_ = false;
}

std::size_t SystemLP::aperture_resident_bytes() const noexcept
{
  std::size_t bytes = 0;
  std::apply(
      [&bytes](const auto&... colls)
      {
        const auto add = [&bytes](const auto& coll) noexcept
        {
          using ElementT = std::remove_cvref_t<decltype(coll)>::value_type;
          if constexpr (HasUpdateAperture<ElementT> && !HasUpdateLP<ElementT>) {
            for (const auto& e : coll.elements()) {
              bytes += e.aperture_state_bytes();
            }
          }
        };
        (add(colls), ...);
      },
      m_collections_);
  return bytes;
}

auto SystemLP::resident_collection_bytes() const -> std::vector<CollectionBytes>
{
  std::vector<CollectionBytes> out;
  std::apply(
      [&out](const auto&... colls)
      {
        const auto add = [&out](const auto& coll)
        {
          using ElementT = std::remove_cvref_t<decltype(coll)>::value_type;
          if constexpr (!HasUpdateAperture<ElementT> || HasUpdateLP<ElementT>) {
            const auto& elements = coll.elements();
            if (elements.empty()) {
              return;
            }
            CollectionBytes item {.count = elements.size()};
            if constexpr (requires { ElementT::Element::class_name; }) {
              item.name = ElementT::Element::class_name.full_name();
            } else {
              item.name = "unnamed";
            }
            item.bytes = elements.size() * sizeof(ElementT);
            if constexpr (HasApproxHeapBytes<ElementT>) {
              for (const auto& e : elements) {
                item.bytes += e.approx_heap_bytes();
              }
            }
            out.push_back(item);
          }
        };
        (add(colls), ...);
      },
      m_collections_);
  return out;
}

std::size_t SystemLP::fingerprint_bytes() const noexcept
{
  const auto& fp = m_fingerprint_;
  std::size_t n = gtopt::approx_heap_bytes(fp.col_template)
      + gtopt::approx_heap_bytes(fp.row_template)
      + gtopt::approx_heap_bytes(fp.incidence)
      + gtopt::approx_heap_bytes(fp.value_classes);
  for (const auto* str : {&fp.col_hash,
                          &fp.row_hash,
                          &fp.structural_hash,
                          &fp.values_exact,
                          &fp.values_rounded,
                          &fp.flat_hash})
  {
    n += str->capacity();
  }
  return n;
}

void SystemLP::account_aperture_resident_collections() const noexcept
{
  const auto bytes = aperture_resident_bytes();
  auto& counters = collection_counters();
  counters[0].fetch_add(1, std::memory_order_relaxed);
  counters[1].fetch_add(bytes, std::memory_order_relaxed);
  // The (debug) line may allocate; a logging failure must not escape
  // this noexcept accounting hook.
  try {
    SPDLOG_DEBUG("aperture-resident collections: scene {} phase {}: {} bytes",
                 scene().uid(),
                 phase().uid(),
                 bytes);
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
}

SystemLP::SystemLP(SystemLP&& other) noexcept
    : m_system_(other.m_system_)
    , m_system_context_(std::move(other.m_system_context_))
    , m_collections_(std::move(other.m_collections_))
    , m_phase_(std::move(other.m_phase_))
    , m_scene_(std::move(other.m_scene_))
    , m_linear_interface_(std::move(other.m_linear_interface_))
    , m_fingerprint_(std::move(other.m_fingerprint_))
    , m_cvar_layout_(std::move(other.m_cvar_layout_))
    , m_cvar_solution_(std::move(other.m_cvar_solution_))
    , m_demand_loss_cells_(std::move(other.m_demand_loss_cells_))
    , m_demand_loss_plan_(std::move(other.m_demand_loss_plan_))
    , m_single_bus_id_(std::move(other.m_single_bus_id_))
    , m_last_mip_start_report_(std::move(other.m_last_mip_start_report_))
    , m_last_unserved_check_report_(other.m_last_unserved_check_report_)
    , m_flat_opts_(std::move(other.m_flat_opts_))
    , m_fingerprint_was_set_(other.m_fingerprint_was_set_)
    , m_collections_built_(other.m_collections_built_)
    , m_disposable_collections_built_(other.m_disposable_collections_built_)
    , m_output_written_(other.m_output_written_)
    , m_output_skipped_(other.m_output_skipped_)
    , m_mip_unsettled_(other.m_mip_unsettled_)
    , m_drop_collections_on_release_(other.m_drop_collections_on_release_)
    , m_pending_state_links_(std::move(other.m_pending_state_links_))
    , m_prev_phase_sys_(other.m_prev_phase_sys_)
    , m_operation_runner_(std::move(other.m_operation_runner_))
    , m_output_plan_(std::move(other.m_output_plan_))
    , m_aperture_state_(std::move(other.m_aperture_state_))
    , m_aperture_state_packed_(other.m_aperture_state_packed_)
    , m_aperture_state_freed_(other.m_aperture_state_freed_)
{
  // Drift guard: the hand-written moves (here and in `operator=`) must
  // name every data member.  `Members` mirrors them in declaration
  // order; a member added to `SystemLP` changes its size and breaks this
  // assert until it is added to both moves and to `Members`.  (A new
  // `bool` may fit in the padding after the existing flags: list it
  // anyway.)
  struct Members
  {
    decltype(m_system_) system;
    decltype(m_system_context_) system_context;
    decltype(m_collections_) collections;
    decltype(m_phase_) phase;
    decltype(m_scene_) scene;
    decltype(m_linear_interface_) linear_interface;
    decltype(m_fingerprint_) fingerprint;
    decltype(m_cvar_layout_) cvar_layout;
    decltype(m_cvar_solution_) cvar_solution;
    decltype(m_demand_loss_cells_) demand_loss_cells;
    decltype(m_demand_loss_plan_) demand_loss_plan;
    decltype(m_single_bus_id_) single_bus_id;
    decltype(m_last_mip_start_report_) last_mip_start_report;
    decltype(m_last_unserved_check_report_) last_unserved_check_report;
    decltype(m_flat_opts_) flat_opts;
    decltype(m_fingerprint_was_set_) fingerprint_was_set;
    decltype(m_collections_built_) collections_built;
    decltype(m_disposable_collections_built_) disposable_collections_built;
    decltype(m_output_written_) output_written;
    decltype(m_output_skipped_) output_skipped;
    decltype(m_mip_unsettled_) mip_unsettled;
    decltype(m_drop_collections_on_release_) drop_collections_on_release;
    decltype(m_pending_state_links_) pending_state_links;
    decltype(m_prev_phase_sys_) prev_phase_sys;
    decltype(m_operation_runner_) operation_runner;
    decltype(m_output_plan_) output_plan;
    decltype(m_aperture_state_) aperture_state;
    decltype(m_aperture_state_packed_) aperture_state_packed;
    decltype(m_aperture_state_freed_) aperture_state_freed;
  };
  static_assert(sizeof(Members) == sizeof(SystemLP),
                "SystemLP gained or lost a data member: update the move "
                "constructor, the move assignment and `Members`");
  // After member-wise move, m_system_context_ still holds a
  // reference_wrapper to the moved-from SystemLP and stale interior
  // pointers into the moved-from m_collections_ tuple.  Re-point both
  // to *this.
  m_system_context_.rebind_system(*this);
}

SystemLP& SystemLP::operator=(SystemLP&& other) noexcept
{
  if (this == &other) {
    return *this;
  }
  // Move-assign invariant: both ends must already refer to the same
  // underlying `System`.  `m_system_context_` holds a stable reference
  // (via its base helpers) into that System's metadata; rebind_system
  // below only re-points its back-reference to *this and rebuilds the
  // collection-pointer table — it does NOT rewire the System reference.
  // Cross-System move-assign would silently leave dangling state, so
  // enforce the invariant unconditionally.  `assert` is compiled out
  // under NDEBUG, so we use `std::terminate` to keep the check live in
  // release builds as well (noexcept-compatible).
  if (&m_system_.get() != &other.m_system_.get()) [[unlikely]] {
    try {
      SPDLOG_CRITICAL(
          "SystemLP move-assign across different System instances — "
          "this would leave m_system_context_ dangling.  Terminating.");
    } catch (...) {
    }
    flush_default_logger_best_effort();
    std::terminate();
  }
  m_system_ = other.m_system_;
  m_system_context_ = std::move(other.m_system_context_);
  m_collections_ = std::move(other.m_collections_);
  m_phase_ = std::move(other.m_phase_);
  m_scene_ = std::move(other.m_scene_);
  m_linear_interface_ = std::move(other.m_linear_interface_);
  m_fingerprint_ = std::move(other.m_fingerprint_);
  m_cvar_layout_ = std::move(other.m_cvar_layout_);
  m_cvar_solution_ = std::move(other.m_cvar_solution_);
  m_demand_loss_cells_ = std::move(other.m_demand_loss_cells_);
  m_demand_loss_plan_ = std::move(other.m_demand_loss_plan_);
  m_single_bus_id_ = std::move(other.m_single_bus_id_);
  m_last_mip_start_report_ = std::move(other.m_last_mip_start_report_);
  m_last_unserved_check_report_ = other.m_last_unserved_check_report_;
  m_flat_opts_ = std::move(other.m_flat_opts_);
  m_fingerprint_was_set_ = other.m_fingerprint_was_set_;
  m_collections_built_ = other.m_collections_built_;
  m_disposable_collections_built_ = other.m_disposable_collections_built_;
  m_output_written_ = other.m_output_written_;
  m_output_skipped_ = other.m_output_skipped_;
  m_mip_unsettled_ = other.m_mip_unsettled_;
  m_drop_collections_on_release_ = other.m_drop_collections_on_release_;
  m_pending_state_links_ = std::move(other.m_pending_state_links_);
  m_prev_phase_sys_ = other.m_prev_phase_sys_;
  m_operation_runner_ = std::move(other.m_operation_runner_);
  m_output_plan_ = std::move(other.m_output_plan_);
  m_aperture_state_ = std::move(other.m_aperture_state_);
  m_aperture_state_packed_ = other.m_aperture_state_packed_;
  m_aperture_state_freed_ = other.m_aperture_state_freed_;
  m_system_context_.rebind_system(*this);
  return *this;
}

std::unique_ptr<OutputPlan> SystemLP::build_output_plan()
{
  auto plan = std::make_unique<OutputPlan>();
  constexpr auto n_types = std::tuple_size_v<collections_t>;
  plan->types.resize(n_types);
  try {
    OutputContext oc(system_context(),
                     linear_interface(),
                     scene().uid(),
                     phase().uid(),
                     phase().is_continuous(),
                     *plan);
    [&]<std::size_t... I>(std::index_sequence<I...> /*seq*/)
    {
      const auto capture_type =
          [&]<std::size_t J>(std::integral_constant<std::size_t, J>
                             /*j*/)
      {
        const auto& coll = std::get<J>(m_collections_);
        using ElementT = std::remove_cvref_t<decltype(coll)>::value_type;
        auto& seg = plan->types[J];
        const auto n_streams = plan->streams.size();
        const auto n_slots = plan->slots.size();
        const auto n_refs = plan->refs.size();
        const auto n_values = plan->values.size();
        const auto n_sum = plan->sum_cols.size();
        oc.reset_plan_taint();
        std::uint32_t count = 0;
        if constexpr (HasAddToOutput<ElementT>) {
          for (const auto& e : coll.elements()) {
            if (e.add_to_output(oc)) {
              ++count;
            }
          }
        }
        // Cross-collection lookups at write-out: no collection may be
        // missing then, so the plan cannot replace the rebuild.
        if (oc.plan_ctx_taint() && plan->usable) {
          plan->usable = false;
          std::string_view cname = "an element type";
          if constexpr (requires { ElementT::Element::class_name.full_name(); })
          {
            cname = ElementT::Element::class_name.full_name();
          }
          plan->unusable_reason =
              std::format("{} reaches system_context()", cname);
        }
        // HasUpdateLP types stay resident and are visited live; a type
        // that read solution values is kept resident too.
        seg.planned = !HasUpdateLP<ElementT> && !oc.plan_read_taint();
        seg.count = count;
        if (!seg.planned) {
          plan->streams.resize(n_streams);
          plan->slots.resize(n_slots);
          plan->refs.resize(n_refs);
          plan->values.resize(n_values);
          plan->sum_cols.resize(n_sum);
        }
        seg.stream_begin = static_cast<std::uint32_t>(n_streams);
        seg.stream_end = static_cast<std::uint32_t>(plan->streams.size());
      };
      (capture_type(std::integral_constant<std::size_t, I> {}), ...);
    }(std::make_index_sequence<n_types> {});
  } catch (const std::exception& e) {
    plan->usable = false;
    plan->unusable_reason = std::format("capture failed: {}", e.what());
  }
  return plan;
}

void SystemLP::capture_output_plan()
{
  auto plan = build_output_plan();
  if (!plan->usable) {
    SPDLOG_DEBUG("output plan: scene {} phase {}: not usable ({}): rebuild",
                 scene().uid(),
                 phase().uid(),
                 plan->unusable_reason);
    return;  // m_output_plan_ stays null: the classic rebuild path
  }
  plan->slots.shrink_to_fit();
  plan->refs.shrink_to_fit();
  plan->values.shrink_to_fit();
  plan->sum_cols.shrink_to_fit();
  plan->streams.shrink_to_fit();
  store_output_plan(*plan,
                    m_flat_opts_.output_plan_storage.value_or(
                        options().output_plan_storage()),
                    m_flat_opts_.low_memory_mode == LowMemoryMode::compress,
                    m_flat_opts_.memory_codec,
                    m_flat_opts_.memory_checksum,
                    m_flat_opts_.spill_store,
                    std::format("plan-s{}-p{}", scene().uid(), phase().uid()));
  auto& counters = output_plan_counters();
  counters[0].fetch_add(1, std::memory_order_relaxed);
  counters[3].fetch_add(plan->bytes(), std::memory_order_relaxed);
  counters[4].fetch_add(plan->spilled_bytes, std::memory_order_relaxed);
  SPDLOG_DEBUG(
      "output plan: scene {} phase {}: {} streams, {} entries, {} bytes{}",
      scene().uid(),
      phase().uid(),
      plan->streams.size(),
      plan->compressed() ? plan->packed.original_size : plan->slots.size(),
      plan->bytes(),
      plan->compressed() ? " (compressed)" : "");
  m_output_plan_ = std::move(plan);
}

std::size_t SystemLP::visit_with_output_plan(OutputContext& oc)
{
  auto& plan = *m_output_plan_;
  std::size_t count = 0;
  [&]<std::size_t... I>(std::index_sequence<I...> /*seq*/)
  {
    const auto visit_type =
        [&]<std::size_t J>(std::integral_constant<std::size_t, J> /*j*/)
    {
      const auto& seg = plan.types[J];
      if (seg.planned) {
        oc.replay(plan, J);
        count += seg.count;
        return;
      }
      const auto& coll = std::get<J>(m_collections_);
      using ElementT = std::remove_cvref_t<decltype(coll)>::value_type;
      if constexpr (HasAddToOutput<ElementT>) {
        for (const auto& e : coll.elements()) {
          if (e.add_to_output(oc)) {
            ++count;
          }
        }
      }
    };
    (visit_type(std::integral_constant<std::size_t, I> {}), ...);
  }(std::make_index_sequence<std::tuple_size_v<collections_t>> {});
  return count;
}

void SystemLP::write_out(OutputSceneSink* sink)
{
  // Idempotence guard: the SDDP simulation pass writes every cell right
  // after its final solve (backend still live, col_sol / row_dual carry
  // the true solved values).  `PlanningLP::write_out` later iterates
  // all cells too — without this guard the later pass would overwrite
  // the sim-pass output with values read from a freshly rehydrated
  // (and possibly un-solved) backend under compress, breaking
  // solution invariance across low_memory modes.
  if (m_output_written_) {
    return;
  }

  // Optimality guard: there is nothing meaningful to emit for a cell
  // whose LP was never solved to optimum.  Under `low_memory=off` the
  // backend is still live and `col_sol` points to an uninitialised
  // vector of zeros; under `compress` the backend was reconstructed
  // from the build-time snapshot and has no primal values either.
  // Writing in either case produced different numbers of zero-filled
  // parquets across modes (the build-time col_scales and per-field
  // holder filters diverge subtly), breaking solution invariance.
  // Short-circuit here so both modes produce the same "no output"
  // result for unsolved cells.  Cells that were actually solved reach
  // this point in the normal path (SDDP sim pass emits while the
  // backend is live and optimal; monolithic leaves the backend live
  // and optimal).
  //
  // A MIP stopped at a time / node / solution limit that holds a
  // feasible incumbent is written too (#1131): `has_usable_solution`
  // is true for it, its primal is the incumbent (the backend stays live
  // after a non-optimal monolithic solve, in every low_memory mode), and
  // an unpolished incumbent has `duals_unavailable()` latched, so the
  // dual outputs are skipped instead of reading the MIP scratch.
  // The duals of the last solve are checked here if nobody read them yet.
  std::ignore = linear_interface().has_finite_duals();
  if (!linear_interface().has_usable_solution()) {
    return;
  }

  // `solution_cache_storage = compressed | disk`: the reads below restore
  // a parked solution cache; park it again once the cell is written (no-op
  // for `memory` or a live backend).
  const ScopeExit park_cache_after_write {
      [this] noexcept { m_linear_interface_.park_solution_cache(); }};

  // Mean-CVaR objective: capture η, u_s, μ_s and the scenario costs now,
  // while the primal / dual vectors are resident (`risk_measure.csv`).
  if (m_cvar_layout_) {
    auto& li = linear_interface();
    if (auto cvar =
            evaluate_cvar(*m_cvar_layout_, li.get_col_sol(), li.get_row_dual()))
    {
      m_cvar_solution_ = std::move(*cvar);
    } else {
      // Never a silently wrong CVaR: no risk_measure rows for this cell.
      m_cvar_solution_.reset();
      SPDLOG_ERROR(
          "scene {} phase {}: {}", scene().uid(), phase().uid(), cvar.error());
    }
  }

  // Early-exit when no output fields are requested.  Every per-element
  // `add_to_output` short-circuits inside `OutputContext` when its
  // `emit_*` flag is unset, so the only outputs that would land on disk
  // are the (already-written) merged planning JSON and — if explicitly
  // requested — the LP fingerprint.  Skipping the entire rebuild +
  // OutputContext setup + visit pipeline saves the whole write-out slice
  // on cells where the user passed `--write-out none` or no output flag
  // implies emission (compress + diagnostics-only runs).  Mark
  // `m_output_written_` so the idempotence guard fires on subsequent
  // calls from PlanningLP's pool.
  if (options().write_out().atoms == OutputFlags::none) {
    if (options().lp_fingerprint()) {
      const auto fname = as_label(
          "lp_fingerprint", "scene", scene().uid(), "phase", phase().uid());
      const auto filepath = (std::filesystem::path(options().output_directory())
                             / (fname + ".json"))
                                .string();
      write_lp_fingerprint(
          fingerprint(), filepath, scene().uid(), phase().uid());
      record_fingerprint_in_manifest();
    }
    m_output_written_ = true;
    return;
  }

  // Collections may have been dropped under LowMemoryMode::compress
  // (end of ctor / release_backend).  Under compress the XLP
  // per-element state (generation_cols, capacity_rows, …) is
  // populated by `add_to_lp` during flatten and cannot be regenerated
  // by a plain `create_collections` — `rebuild_collections_if_needed()`
  // runs a throw-away flatten for those side effects.  Called from
  // here (not from `ensure_lp_built`) so the expensive flatten only
  // runs at output time, not on every forward/backward phase solve.
  // Under off, a plain `create_collections` is sufficient.
  // Per-stage timers for `--trace-log` (SPDLOG_TRACE: a cheap atomic
  // level load, arguments not evaluated, when trace is off).
  using clock = std::chrono::steady_clock;
  const auto t_start = clock::now();

  // `output_plan = capture`: replay the plan recorded at the build when
  // the resident collections (HasUpdateLP + the types the plan keeps)
  // are alive and the dropped ones were not rebuilt meanwhile (then the
  // live visit is as cheap).  An evicted cell (`clear_collections_for_
  // eviction`) lost the resident types too: classic rebuild.
  const bool use_plan = m_output_plan_ != nullptr && m_output_plan_->usable
      && m_collections_built_ && !m_disposable_collections_built_;
  if (m_output_plan_ != nullptr) {
    auto& counters = output_plan_counters();
    counters[use_plan ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
    if (!use_plan) {
      SPDLOG_DEBUG(
          "output plan: scene {} phase {}: collections {} — rebuild "
          "write-out",
          scene().uid(),
          phase().uid(),
          m_collections_built_ ? "already rebuilt" : "evicted");
      m_output_plan_.reset();
    } else {
      m_output_plan_->expand();
    }
  }
  if (use_plan) {
    // Nothing to rebuild.
  } else if (collections_droppable()) {
    // Compress (and SDDP / cascade `off`) drop the disposable
    // collections after the build, so on the write pass we need to
    // re-populate the XLP per-element col/row indices via a throw-away
    // flatten.  Monolithic `off` never drops them.
    rebuild_collections_if_needed();
  } else if (!m_collections_built_) {
    discard_aperture_state();
    create_collections(m_system_context_, system(), m_collections_);
    m_collections_built_ = true;
    m_system_context_.rebind_system(*this);
  }
  // A type visited live may read the packed aperture state.
  restore_aperture_state();
  const auto t_rebuild = clock::now();

  OutputContext oc(system_context(),
                   linear_interface(),
                   scene().uid(),
                   phase().uid(),
                   phase().is_continuous());
  const auto t_oc = clock::now();

  const auto count = use_plan
      ? visit_with_output_plan(oc)
      : visit_elements(collections(),
                       [&oc](const auto& e)
                       {
                         using T = std::decay_t<decltype(e)>;
                         // Skip at compile time any element
                         // without an `add_to_output`; the
                         // `HasAddToOutput` capability is the
                         // discriminator (mirrors the `HasAddToLp`
                         // gating in `add_to_lp`).  This also
                         // picks up output-only / planning-level
                         // elements that have no per-block
                         // `add_to_lp`.
                         if constexpr (!HasAddToOutput<T>) {
                           return true;
                         } else {
                           return e.add_to_output(oc);
                         }
                       });
  const auto t_visit = clock::now();

  if (count <= 0) {
    m_output_plan_.reset();
    SPDLOG_WARN("No elements added to output");
    return;
  }

  if (m_operation_runner_ != nullptr) {
    m_operation_runner_->add_to_output(oc);
  }
  oc.write(sink);
  const auto t_write = clock::now();
  // The plan has served its single write: free it.  Not before
  // `oc.write`: the replayed streams' keys view the plan's strings.
  m_output_plan_.reset();

  // Run-failing checks found while emitting (battery_spill_check = error):
  // raised only now, so the cell's output streams are complete on disk.
  if (const auto& errors = oc.deferred_errors(); !errors.empty()) {
    std::string msg;
    for (const auto& e : errors) {
      msg += msg.empty() ? e : "; " + e;
    }
    throw std::runtime_error(msg);
  }

  const auto total_cell_ms =
      std::chrono::duration<double, std::milli>(t_write - t_start).count();

  SPDLOG_TRACE(
      "SystemLP::write_out [scene={} phase={}]: "
      "rebuild_coll={:.1f}ms, OutputContext={:.1f}ms, "
      "visit_elements={:.1f}ms, oc.write={:.1f}ms, total={:.1f}ms",
      scene().uid(),
      phase().uid(),
      std::chrono::duration<double, std::milli>(t_rebuild - t_start).count(),
      std::chrono::duration<double, std::milli>(t_oc - t_rebuild).count(),
      std::chrono::duration<double, std::milli>(t_visit - t_oc).count(),
      std::chrono::duration<double, std::milli>(t_write - t_visit).count(),
      total_cell_ms);

  // Feed the process-wide counters used by the runner's final
  // "Write output time" report.  See `SystemLP::total_write_ms` doc
  // for why the runner's own stopwatch is misleading under SDDP.
  write_out_total_ms_counter().fetch_add(total_cell_ms,
                                         std::memory_order_relaxed);
  write_out_cells_counter().fetch_add(1, std::memory_order_relaxed);
  {
    using ms = std::chrono::duration<double, std::milli>;
    auto& stages = write_out_stage_ms();
    stages[0].fetch_add(ms(t_rebuild - t_start).count(),
                        std::memory_order_relaxed);
    stages[1].fetch_add(ms(t_visit - t_oc).count(), std::memory_order_relaxed);
    stages[2].fetch_add(ms(t_write - t_visit).count(),
                        std::memory_order_relaxed);
  }

  // Write LP fingerprint if requested
  if (options().lp_fingerprint()) {
    const auto fname = as_label(
        "lp_fingerprint", "scene", scene().uid(), "phase", phase().uid());
    const auto filepath = (std::filesystem::path(options().output_directory())
                           / (fname + ".json"))
                              .string();
    write_lp_fingerprint(fingerprint(), filepath, scene().uid(), phase().uid());
    record_fingerprint_in_manifest();
  }

  m_output_written_ = true;
}

void SystemLP::accumulate_convergence_indicators(SceneIndex scene_index,
                                                 PhaseIndex phase_index)
{
  // Precondition: the LP has just been solved to optimum (the SDDP
  // forward pass is the only caller and gates on `result.has_value()
  // && solve_status == 0`).  Reading slack column values out of an
  // unsolved backend would silently return zero, so short-circuit here
  // if a future caller forgets the gate.
  auto& li = linear_interface();
  if (!li.is_optimal()) {
    return;
  }

  auto& stats = li.mutable_solver_stats();
  const auto col_sol = li.get_col_sol();

  // Tiny adapter: read an optional<ColIndex> as a weighted col-sol
  // value, folding "column not created" into a no-op `0.0`.  The slack
  // columns are inherently sparse (created only when the corresponding
  // *_cost is set on the input element), so the optional gate fires for
  // most (scenario, stage, block, element) cells on a typical model.
  const auto weighted = [&col_sol](std::optional<ColIndex> c,
                                   double w) noexcept -> double
  {
    return c.transform([&](auto col) { return w * col_sol[col]; })
        .value_or(0.0);
  };

  // m³/s × 1 h ÷ 1e6 m³/hm³ → block-duration must already be in hours,
  // which `BlockLP::duration()` guarantees throughout gtopt.
  constexpr double m3s_h_to_hm3 = 3600.0 / 1.0e6;

  for (auto&& [scenario, stage] :
       gtopt::compat::cartesian_product(scene().scenarios(), phase().stages()))
  {
    const double pw = scenario.probability_factor();

    // ── Demand.fail  →  unserved_demand [MWh] ──────────────────────────
    //
    // Post-P0 the `fail` LP variable is gone; `DemandLP::fail_sol_at`
    // reconstructs the value from cached `block_lmax_values_` and
    // `load_cols`'s primal solution (`max(0, lmax − load_sol)`).
    // Same per-block scaling (probability × duration) as the
    // pre-substitution `weighted(fail_col, ...)` path.
    for (auto&& [d, blk] :
         gtopt::compat::cartesian_product(elements<DemandLP>(), stage.blocks()))
    {
      stats.unserved_demand +=
          d.fail_sol_at(scenario, stage, blk, col_sol) * pw * blk.duration();
    }

    // ── FlowRight.fail  →  unserved_flow [hm³] ─────────────────────────
    //
    // Post-P0 the `fail` LP variable is gone; `FlowRightLP::fail_sol_at`
    // reconstructs the value from cached `block_discharge_values_` and
    // `flow_cols`'s primal solution (`max(0, discharge − flow_sol)`).
    // Same per-block scaling (probability × duration × m³/s·h → hm³) as
    // the pre-substitution `weighted(fail_col, ...)` path.
    for (auto&& [f, blk] : gtopt::compat::cartesian_product(
             elements<FlowRightLP>(), stage.blocks()))
    {
      stats.unserved_flow += f.fail_sol_at(scenario, stage, blk, col_sol) * pw
          * blk.duration() * m3s_h_to_hm3;
    }

    // ── Reservoir.soft_emin / efin_slack  →  hm³ ───────────────────────
    //
    // Only ReservoirLP is included here: BatteryLP and LngTerminalLP
    // share the same `soft_emin_col_at` / `efin_slack_col_at` accessors
    // (inherited from `StorageLP<>`) but their slack columns are in MWh
    // and m³ respectively, so summing them into hm³ accumulators would
    // mix units.  Extend with separate fields if those storage families
    // ever need their own convergence indicators.
    for (const auto& r : elements<ReservoirLP>()) {
      stats.soft_emin_deficit +=
          weighted(r.soft_emin_col_at(scenario, stage), pw);
      stats.efin_deficit += weighted(r.efin_slack_col_at(scenario, stage), pw);
    }
  }

  // scene_index / phase_index are accepted for callsite consistency with
  // the surrounding SDDP forward-pass logs; the SystemLP already owns
  // the corresponding `scene()` / `phase()` LP objects so we read the
  // uids straight from them rather than going back through the
  // SimulationLP.  Cast suppresses unused-parameter warnings under
  // builds that disable spdlog::trace at compile time.
  (void)scene_index;
  (void)phase_index;
  SPDLOG_TRACE(
      "SystemLP::accumulate_convergence_indicators [scene={} phase={}]: "
      "UD={:.3g} UF={:.3g} SEm={:.3g} Efin={:.3g}",
      scene().uid(),
      phase().uid(),
      stats.unserved_demand,
      stats.unserved_flow,
      stats.soft_emin_deficit,
      stats.efin_deficit);
}

void SystemLP::record_demand_loss_plan()
{
  const auto& sc = system_context();
  auto plan = std::make_unique<DemandLossPlan>();
  for (auto&& [scenario, stage] :
       gtopt::compat::cartesian_product(scene().scenarios(), phase().stages()))
  {
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      plan->begin_cell(
          stage.uid(), buid, scenario.probability_factor(), block.duration());
      for (const auto& l : elements<LineLP>()) {
        if (const auto flow = l.signed_flow_terms(scenario, stage, buid);
            !flow.empty())
        {
          plan->add_line(flow, l.analytic_loss_at(sc, stage, buid));
        }
      }
      for (auto& d : elements<DemandLP>()) {
        if (!d.is_coupled_load(sc)) {
          const auto load = d.withdrawn_load_terms(scenario, stage, buid);
          plan->add_demand(load.cols, load.offset);
        }
      }
    }
  }
  plan->shrink_to_fit();
  m_demand_loss_plan_ = std::move(plan);
}

void SystemLP::capture_demand_losses()
{
  if (m_demand_loss_plan_ == nullptr) {
    throw std::logic_error(
        std::format("scene {} phase {}: demand_loss_estimate needs the line "
                    "losses of this LP, but it was built without a demand "
                    "loss plan",
                    scene().uid(),
                    phase().uid()));
  }
  const auto& li = linear_interface();
  if (!li.is_optimal()) {
    return;
  }
  m_demand_loss_cells_ = m_demand_loss_plan_->evaluate(li.get_col_sol());
}

double SystemLP::agreement_rewards_objective() const
{
  const auto& li = linear_interface();
  if (!li.is_optimal()) {
    return 0.0;
  }
  double total = 0.0;
  for (auto&& [scenario, stage] :
       gtopt::compat::cartesian_product(scene().scenarios(), phase().stages()))
  {
    for (const auto& f : elements<FlowRightLP>()) {
      total += f.reward_objective(scenario, stage, li);
    }
    for (const auto& v : elements<VolumeRightLP>()) {
      total += v.reward_objective(scenario, stage, li);
    }
  }
  return total;
}

auto SystemLP::write_lp(const std::string& filename,
                        LpFileFormat format,
                        LpFormatFallback fallback,
                        std::optional<fio::FileCodec> codec) const
    -> std::expected<std::string, Error>
{
  // Use UIDs (always valid: default Phase/Scene are assigned uid=0 in
  // simulation_lp.cpp when phase_array/scene_array are empty).
  // Naming convention: {stem}_scene_{scene_uid}_phase_{phase_uid}
  const auto fname =
      as_label(filename, "scene", scene().uid(), "phase", phase().uid());

  return linear_interface().write_lp(fname, format, fallback, codec);
}

namespace
{

/// TEST-ONLY: `GTOPT_TEST_FORCE_MIP_FAIL=1` makes the MIP solve that follows
/// a MIP start end in a solver error without a solution (a real one needs
/// numerical trouble at the root).  Read fresh on every call.
[[nodiscard]] bool test_force_mip_fail() noexcept
{
#ifdef GTOPT_TEST_HOOKS
  const char* const v = std::getenv("GTOPT_TEST_FORCE_MIP_FAIL");
  return v != nullptr && v[0] == '1';
#else
  return false;  // test hooks compiled out (GTOPT_TEST_HOOKS, Release)
#endif
}

}  // namespace

std::expected<int, Error> SystemLP::resolve(const SolverOptions& solver_options)
{
  auto result = resolve_model(solver_options);
  // The output and the checks after this solve read the duals: a solution
  // with unusable ones is a failed solve.
  if (const auto& li = linear_interface();
      result.has_value() && !li.has_finite_duals())
  {
    return std::unexpected(li.refused_solution_error());
  }
  return result;
}

std::expected<int, Error> SystemLP::resolve_model(
    const SolverOptions& solver_options)
{
  auto& li = linear_interface();

  // `solver_options.time_limit` is a wall-clock budget for this whole solve:
  // the MIP-start stages below (LP relaxation, repair) draw from it and the
  // MIP solve gets what they leave (see `budgeted` further down).
  // Budget origin on ActiveClock (suspended time excluded by default).
  const auto solve_t0 = ActiveClock::now();
  bool ran_mip_start = false;
  // The verified start and its verify basis (kept by `apply_mip_start` for
  // the final fixed-integer LP) are released on every exit.
  const ScopeExit release_start_copies {[&]
                                        {
                                          if (m_last_mip_start_report_) {
                                            auto& rep =
                                                *m_last_mip_start_report_;
                                            rep.start_solution = {};
                                            rep.start_basis.reset();
                                            rep.start_duals.reset();
                                          }
                                        }};

  // Served-load columns for the unserved-energy guard and the post-MIP
  // unserved check: the load / failure-curve tranche columns of every
  // demand whose curtailment is penalised (failure = upper bound − value),
  // with their block durations.  Coupled loads (a Converter's battery
  // charge, a Pump's demand) are dispatchable, not demand to serve, and are
  // skipped.  Collected only for problems with integer columns.
  const auto ms_all_opts = options().mip_start_options();
  const bool ms_runs = ms_all_opts.enabled.value_or(
                           DefaultRef<Bool> {"monolithic.mip-start", "enabled"})
      || ms_all_opts.relax.check.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.relax", "check"});
  const bool check_on = ms_all_opts.unserved_check.enabled.value_or(
      DefaultRef<Bool> {"monolithic.mip-start.unserved-check", "enabled"});
  const bool guard_on = ms_runs
      && ms_all_opts.unserved_guard.enabled.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.unserved-guard", "enabled"});
  std::vector<int> served_load_cols;
  std::vector<double> served_load_dur;
  if ((guard_on || check_on) && li.has_integer_cols()) {
    std::unordered_set<std::size_t> coupled;
    for (const auto& conv : elements<ConverterLP>()) {
      coupled.insert(
          static_cast<std::size_t>(element_index(conv.demand_sid())));
    }
    for (const auto& pump : elements<PumpLP>()) {
      coupled.insert(
          static_cast<std::size_t>(element_index(pump.demand_sid())));
    }
    const auto& demands = elements<DemandLP>();
    for (std::size_t d = 0; d < demands.size(); ++d) {
      const auto& dem = demands[d];
      if (coupled.contains(d) || !dem.fail_penalized()) {
        continue;
      }
      for (const auto& scenario : scene().scenarios()) {
        for (const auto& stage : phase().stages()) {
          for (const auto& blk : stage.blocks()) {
            const auto& load_cols = dem.lookup_load_cols(scenario, stage);
            const auto it = load_cols.find(blk.uid());
            if (it == load_cols.end()) {
              continue;
            }
            const auto segs = dem.load_segment_cols(scenario, stage, blk.uid());
            if (segs.empty()) {
              served_load_cols.push_back(static_cast<int>(it->second));
              served_load_dur.push_back(blk.duration());
              continue;
            }
            for (const auto& seg : segs) {
              served_load_cols.push_back(static_cast<int>(seg));
              served_load_dur.push_back(blk.duration());
            }
          }
        }
      }
    }
  }

  // ── Initial-MIP-solution (warm-start) pipeline ────────────────────────
  //
  // Before the MIP solve, optionally solve the LP relaxation (diagnosing
  // feasibility) and inject a starting integer solution so the solver
  // bypasses its costly node-0 heuristic incumbent (the "incumbent cliff").
  // Gated so pure-LP solves and runs that don't enable the feature pay
  // nothing; `apply_mip_start` itself no-ops when there are no integer cols.
  if (const auto mip_start_opts = options().mip_start_options();
      mip_start_opts.enabled.value_or(
          DefaultRef<Bool> {"monolithic.mip-start", "enabled"})
      || mip_start_opts.relax.check.value_or(
          DefaultRef<Bool> {"monolithic.mip-start.relax", "check"}))
  {
    // Build per-(scenario, commitment) run-length + logic info so the
    // generators can repair a rounded commitment.  ONE ENTRY PER UNIT (not only
    // those with min-up/down limits): the `CommitmentLogicRule` needs the
    // startup/shutdown columns of EVERY commitment to make v/w consistent with
    // u, and `MinUpDownRule` self-skips units with no run-length limit.  Status
    // / startup / shutdown columns are kept in chronological (stage, block)
    // order, parallel to the block durations; a v/w index is < 0 when that
    // block has no such column.
    std::vector<CommitmentRunInfo> commitments;
    for (const auto& scenario : scene().scenarios()) {
      for (const auto& comm : elements<CommitmentLP>()) {
        // Every commitment with status columns: a plain one (gates a
        // generator), a configuration (`members`: its integer y, keyed by
        // the commitment uid only), a member share (continuous u_k, never
        // seeded) and a demand target (battery charge mode).
        CommitmentRunInfo info {
            // Times by start type: the longest serves every start.
            .min_up_hours =
                comm.commitment().longest_min_up_time().value_or(0.0),
            .min_down_hours = comm.commitment().min_down_time.value_or(0.0),
            .initial_status = comm.commitment().initial_status.value_or(0.0),
            .uid = comm.targets_generator()
                ? element<GeneratorLP>(comm.generator_sid()).uid()
                : unknown_uid,
            .commitment_uid = comm.uid(),
            .is_member = comm.is_member(),
        };
        for (const auto& stage : phase().stages()) {
          // Block-formulation stages carry no logic / min up-down rows.
          if (!stage.is_chronological()) {
            continue;
          }
          const auto* ucols = comm.find_status_cols(scenario, stage);
          if (ucols == nullptr) {
            continue;
          }
          const auto* vcols = comm.find_startup_cols(scenario, stage);
          const auto* wcols = comm.find_shutdown_cols(scenario, stage);
          for (const auto& blk : stage.blocks()) {
            const auto it = ucols->find(blk.uid());
            if (it == ucols->end()) {
              continue;
            }
            info.status_cols.push_back(static_cast<int>(it->second));
            info.durations.push_back(blk.duration());
            info.block_uids.push_back(value_of(blk.uid()));
            int vcol = -1;
            int wcol = -1;
            if (vcols != nullptr) {
              if (const auto vit = vcols->find(blk.uid()); vit != vcols->end())
              {
                vcol = static_cast<int>(vit->second);
              }
            }
            if (wcols != nullptr) {
              if (const auto wit = wcols->find(blk.uid()); wit != wcols->end())
              {
                wcol = static_cast<int>(wit->second);
              }
            }
            info.startup_cols.push_back(vcol);
            info.shutdown_cols.push_back(wcol);
          }
        }
        if (!info.status_cols.empty()) {
          // Integrality of the status columns (all share u's domain): a
          // `relax` commitment, a member share or a relaxed phase is
          // continuous — a commitment-keyed seed row is ignored there.
          info.is_integer = !info.is_member
              && li.is_integer(ColIndex {info.status_cols.front()});
          commitments.push_back(std::move(info));
        }
      }
    }

    // Build per storage-injection unit the `PeakInjectionRule` data.  This is
    // the whole point of the domain rules — encoding power-system knowledge the
    // generic round cannot — so it is ON BY DEFAULT (set
    // `domain_rules.peak_injection.enabled=false` to disable).  Two unit
    // classes, distinguished by
    // topology and seeded with different windows:
    //
    //   - HYDRO  — any turbine-linked generator (the reservoir/hydro fleet):
    //     seed its commitment `u` ON across the evening PEAK window so it
    //     injects when the system is most stressed.
    //   - BATTERY — any converter's discharge generator (battery discharge,
    //     including the `<bat>_gen` synthesised by `System::expand_batteries`):
    //     seed its activity binary ON across BOTH the SOLAR charge window and
    //     the evening PEAK discharge window — a single daily charge→discharge
    //     cycle.  An `expand_batteries` battery exposes ONE shared activity
    //     binary (the `uc_<bat>_gen` commitment `u`), gating both charge and
    //     discharge (see `converter_lp.cpp` "one true source for u_commit"); it
    //     has no separate, reachable charge/discharge binaries, so the binary
    //     just marks "active" while the continuous charge/discharge columns
    //     (optimized by the MIP) choose the direction in each window.
    //
    // Both classes resolve their `u` through the SAME
    // `CommitmentLP::find_status_cols` path the run-length loop above uses.
    // Hour-of-day is `(stage.timeinit + intra-stage cumulative duration) mod
    // 24` (planning horizon starts at hour 0) — only chronological stages carry
    // status columns, which is exactly where a wall-clock hour is meaningful.
    std::vector<PeakInjectionInfo> injections;
    if (const auto& pinj = mip_start_opts.domain_rules.peak_injection;
        pinj.enabled.value_or(DefaultRef<Bool> {
            "monolithic.mip-start.domain-rules.peak-injection", "enabled"}))
    {
      const double peak_lo = pinj.peak_window.start.value_or(DefaultRef<Real> {
          "monolithic.mip-start.domain-rules.peak-injection.peak-window",
          "start"});
      const double peak_hi = pinj.peak_window.end.value_or(DefaultRef<Real> {
          "monolithic.mip-start.domain-rules.peak-injection.peak-window",
          "end"});
      const double solar_lo =
          pinj.solar_window.start.value_or(DefaultRef<Real> {
              "monolithic.mip-start.domain-rules.peak-injection.solar-window",
              "start"});
      const double solar_hi = pinj.solar_window.end.value_or(DefaultRef<Real> {
          "monolithic.mip-start.domain-rules.peak-injection.solar-window",
          "end"});

      // Bucket each injection generator by class.  A generator is hydro XOR
      // battery (turbine-linked vs converter-discharge), so the two sets don't
      // overlap in practice; battery takes precedence if they ever did.
      std::unordered_set<Uid> hydro_gen_uids;
      std::unordered_set<Uid> battery_gen_uids;
      // Resolve a generator FK to the GeneratorLP's own uid — a stable identity
      // independent of whether the reference was by uid or name (element()
      // looks both up).  Turbine / converter / commitment generator FKs are
      // validated at planning load, so the lookup always resolves (same
      // precedent as turbine_lp.cpp / converter_lp.cpp resolving their
      // generator directly).
      // NB: concrete `GeneratorLPSId` parameter (not `const auto&`) — a
      // GENERIC lambda capturing `this` ICEs g++-14 (the CI compiler):
      // "trying to capture 'this' in instantiation of generic lambda".  All
      // three callers (turbine/converter/commitment `generator_sid()`) return
      // `GeneratorLPSId`, so a non-generic lambda is exact and dodges the bug.
      const auto gen_uid_of = [&](const GeneratorLPSId& gen_sid) -> Uid
      { return element<GeneratorLP>(gen_sid).uid(); };
      for (const auto& turb : elements<TurbineLP>()) {
        hydro_gen_uids.insert(gen_uid_of(turb.generator_sid()));
      }
      for (const auto& conv : elements<ConverterLP>()) {
        battery_gen_uids.insert(gen_uid_of(conv.generator_sid()));
      }

      if (!hydro_gen_uids.empty() || !battery_gen_uids.empty()) {
        for (const auto& scenario : scene().scenarios()) {
          for (const auto& comm : elements<CommitmentLP>()) {
            if (!comm.targets_generator()) {
              continue;
            }
            const Uid gu = gen_uid_of(comm.generator_sid());
            const bool is_battery = battery_gen_uids.contains(gu);
            const bool is_hydro = !is_battery && hydro_gen_uids.contains(gu);
            if (!is_battery && !is_hydro) {
              continue;  // not a storage / hydro injection commitment
            }
            // Returns true when block at hour-of-day `hod` should be seeded ON.
            const auto in_seed_window = [&](double hod)
            {
              const bool in_peak = (hod >= peak_lo && hod < peak_hi);
              if (!is_battery) {
                return in_peak;  // hydro: evening peak only
              }
              const bool in_solar = (hod >= solar_lo && hod < solar_hi);
              return in_peak || in_solar;  // battery: charge + discharge cycle
            };
            PeakInjectionInfo info;
            for (const auto& stage : phase().stages()) {
              if (!stage.is_chronological()) {
                continue;  // no wall-clock hour-of-day → no seed window
              }
              const auto* ucols = comm.find_status_cols(scenario, stage);
              // Accumulate the absolute hour over EVERY block (whether or not
              // it carries a status column) so the hour-of-day stays correct
              // across P1-elided blocks.
              double hour = stage.timeinit();
              for (const auto& blk : stage.blocks()) {
                const bool seed = in_seed_window(std::fmod(hour, 24.0));
                if (ucols != nullptr) {
                  const auto it = ucols->find(blk.uid());
                  if (it != ucols->end()) {
                    info.status_cols.push_back(static_cast<int>(it->second));
                    info.is_peak.push_back(seed ? static_cast<char>(1)
                                                : static_cast<char>(0));
                  }
                }
                hour += blk.duration();
              }
            }
            if (!info.status_cols.empty()) {
              injections.push_back(std::move(info));
            }
          }
        }
      }
    }

    // `scip_repair` builds a second backend from the flattened LP; pass the
    // retained snapshot when present (nullptr otherwise → that method
    // self-skips).  Other methods ignore it.
    auto ms = apply_mip_start(li,
                              solver_options,
                              mip_start_opts,
                              commitments,
                              injections,
                              li.flat_lp_snapshot(),
                              served_load_cols);
    if (!ms) {
      return std::unexpected(std::move(ms.error()));
    }
    m_last_mip_start_report_ = std::move(*ms);
    ran_mip_start = true;
  }

  // ── Root LP basis cache (Experiment A) ────────────────────────────────
  //
  // The full-model root LP relaxation is IDENTICAL across warm-start runs (the
  // integer MIP-start only feeds the incumbent heuristic, not the relaxation),
  // yet CPLEX recomputes a cold barrier+crossover on every run.  When a cache
  // path is configured:
  //   - file PRESENT → load the cached basis and install it before the MIP
  //     solve; switch the MIP root LP to primal simplex + Advance (via
  //     `advanced_basis`) so CPLEX enters at the optimal vertex (≈0 simplex
  //     iterations).  CRITICAL: barrier (`LPMethod=4`, as the bundled
  //     cplex.prm pins) IGNORES an installed basis, so the basis MUST force
  //     the root to primal simplex — that is exactly what `advanced_basis`
  //     does in the CPLEX backend (`ADVIND=1` + primal `LPMethod`/StartAlg).
  //   - file MISSING → solve cold, then capture and save the root LP basis
  //     for later runs.
  // Only the CPLEX backend implements basis I/O; other backends return nullopt
  // from get_basis / false from set_basis and this degrades cleanly to a
  // normal cold solve.  Failures here NEVER fail the solve (warn + continue).
  const auto rb_opts = options().mip_start_options();
  const bool rb_enabled = rb_opts.root_basis_cache_file.has_value()
      && !rb_opts.root_basis_cache_file->empty();
  bool rb_loaded = false;
  auto effective_opts = solver_options;
  if (rb_enabled) {
    const std::filesystem::path rb_path {*rb_opts.root_basis_cache_file};
    std::error_code ec;
    if (std::filesystem::exists(rb_path, ec) && !ec) {
      if (auto basis = load_basis(rb_path); basis) {
        if (li.set_basis(std::move(*basis))) {
          // Honor the installed basis: force the (MIP root or LP) solve onto
          // primal simplex with Advance=1 so the barrier is skipped.
          // `dual` (rolling re-dispatch): only RHS / bounds changed since
          // the basis was saved, so it is still dual feasible.
          effective_opts.advanced_basis = true;
          effective_opts.algorithm =
              rb_opts.root_basis_cache_dual() ? LPAlgo::dual : LPAlgo::primal;
          rb_loaded = true;
          SPDLOG_INFO(
              "root-basis [scene={} phase={}]: loaded from {} ({} cols, {} "
              "rows) — root enters at cached vertex ({} simplex)",
              scene().uid(),
              phase().uid(),
              rb_path.string(),
              li.get_numcols(),
              li.get_numrows(),
              rb_opts.root_basis_cache_dual() ? "dual" : "primal");
        } else {
          SPDLOG_WARN(
              "root-basis [scene={} phase={}]: set_basis rejected the cached "
              "basis from {} (dimension mismatch or backend without basis "
              "support) — solving cold",
              scene().uid(),
              phase().uid(),
              rb_path.string());
        }
      } else {
        SPDLOG_WARN("root-basis [scene={} phase={}]: {} — solving cold",
                    scene().uid(),
                    phase().uid(),
                    basis.error().message);
      }
    }
  }

  // Charge the MIP-start pipeline's wall time against the time_limit
  // budget.  The MIP always gets at least `min_retry_time_slice_s` so an
  // injected start is still evaluated (and its incumbent returned) when the
  // warm-start stages consumed the whole budget.
  auto budgeted = rb_loaded ? effective_opts : solver_options;
  if (ran_mip_start) {
    const double elapsed = ActiveClock::seconds_since(solve_t0);
    if (const auto remaining =
            remaining_time_limit(budgeted.time_limit, elapsed);
        remaining.has_value() && *remaining < budgeted.time_limit.value_or(0.0))
    {
      budgeted.time_limit = std::max(*remaining, min_retry_time_slice_s);
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: time_limit budget {:.1f}s, "
          "{:.1f}s used by the MIP-start stages — {:.1f}s left for the solve",
          scene().uid(),
          phase().uid(),
          solver_options.time_limit.value_or(0.0),
          elapsed,
          *budgeted.time_limit);
    }
  }
  // ── MIP polish reserve ────────────────────────────────────────────────
  //
  // With `mip_polish` on (default) every MIP stop that holds an incumbent
  // is followed by the fixed-integer LP (`LinearInterface::polish_mip`).
  // That LP draws from the same `time_limit` budget: hold a reserve back
  // from the MIP so a MIP stopped by its limit still leaves the polish
  // room inside the budget.
  const bool has_discrete = li.sos2_set_count() > 0 || li.has_integer_cols();
  const bool polish_on = solver_options.mip_polish.value_or(
                             DefaultRef<bool> {"solver", "mip-polish"})
      && has_discrete;
  if (polish_on && budgeted.time_limit.has_value()
      && *budgeted.time_limit > 0.0)
  {
    if (const double reserve = mip_polish_reserve(solver_options.time_limit);
        reserve > 0.0)
    {
      budgeted.time_limit =
          std::max(*budgeted.time_limit - reserve, min_retry_time_slice_s);
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: MIP time limit {:.1f}s "
          "({:.1f}s of the {:.1f}s budget reserved for the MIP polish LP)",
          scene().uid(),
          phase().uid(),
          *budgeted.time_limit,
          reserve,
          solver_options.time_limit.value_or(0.0));
    }
  }

  // Options of the polish / dual-recovery LP.  Enable crossover so a
  // barrier backend produces clean vertex duals — `automatic` lets CPLEX
  // pick the cheaper of primal/dual crossover.  With the polish on, the LP
  // gets whatever is left of the `time_limit` budget (at least
  // `min_mip_polish_time_slice_s`); with it off, the legacy dual-recovery
  // pass keeps the caller's limit.
  const auto polish_options = [&]
  {
    auto lp_opts = solver_options;
    lp_opts.crossover = CrossoverMode::automatic;
    if (polish_on) {
      const double elapsed = ActiveClock::seconds_since(solve_t0);
      if (const auto remaining =
              remaining_time_limit(solver_options.time_limit, elapsed))
      {
        lp_opts.time_limit = std::max(*remaining, min_mip_polish_time_slice_s);
      }
    }
    return lp_opts;
  };

  // `mip_start.reuse_verify_solution`: publish the verified start's own LP
  // solution as the final one, when the final LP would give the same kind of
  // duals (vertex duals need a basis; interior duals need
  // `mip_polish_crossover = none`).  Nullopt: solve the final LP.
  const auto publish_verified_start =
      [&](double incumbent_obj,
          bool mip_optimal) -> std::optional<LinearInterface::MipPolishOutcome>
  {
    if (!ran_mip_start || !m_last_mip_start_report_
        || !m_last_mip_start_report_->start_duals.has_value()
        || li.sos2_set_count() > 0)
    {
      return std::nullopt;
    }
    auto& rep = *m_last_mip_start_report_;
    if (const auto start_obj = rep.start_obj.value_or(incumbent_obj);
        !detail::start_matches_incumbent(start_obj, incumbent_obj))
    {
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: the verify LP's objective {} "
          "is not the incumbent's {}: its solution is not reused",
          scene().uid(),
          phase().uid(),
          confidential_value(start_obj, 10),
          confidential_value(incumbent_obj, 10));
      return std::nullopt;
    }
    const bool interior = !rep.start_basis.has_value();
    if (interior && solver_options.mip_polish_crossover != CrossoverMode::none)
    {
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: the verify LP has no basis "
          "and vertex duals are asked for (mip_polish_crossover is not "
          "none): its solution is not reused",
          scene().uid(),
          phase().uid());
      return std::nullopt;
    }
    auto out = li.publish_fixed_solution(rep.start_solution,
                                         rep.start_duals->col_cost,
                                         rep.start_duals->row_dual,
                                         rep.start_duals->obj_raw,
                                         incumbent_obj,
                                         mip_optimal,
                                         interior);
    rep.solution_reused = out.has_value();
    return out;
  };

  // ── Skip a MIP its relaxation bound already proves ─────────────────────
  //
  // `mip_start.skip_proven`: the LP relaxation bound proves the verified
  // start within the MIP gap (`MipStartReport::mip_proven`), so the MIP
  // would only return the start as its incumbent.  Solve the start's
  // fixed-integer LP instead — the same LP the post-MIP polish / dual
  // recovery solves after a MIP — warm from the verify basis when kept.
  // The stages that need a real MIP solution keep the MIP: the root-basis
  // cache, the integer dump, a non-fixed pricing LP, and the post-MIP
  // unserved check of a start not built under the unserved guard.  A
  // failed fixed LP falls back to the MIP (the start is re-injected: the
  // fixed pass solved over it).
  if (ran_mip_start && m_last_mip_start_report_
      && m_last_mip_start_report_->mip_proven)
  {
    auto& rep = *m_last_mip_start_report_;
    const auto skip_sel = options().write_out();
    const bool skip_wants_duals = has_flag(skip_sel.atoms, OutputFlags::dual)
        || has_flag(skip_sel.atoms, OutputFlags::reduced_cost);
    const auto skip_pricing = options().pricing_mode();
    std::string_view veto;
    if (rep.start_solution.empty()) {
      veto = "the start was not kept";
    } else if (rb_enabled) {
      veto = "root_basis_cache_file needs the MIP root basis";
    } else if (ms_all_opts.dump_file.has_value()
               && !ms_all_opts.dump_file->empty())
    {
      veto = "dump_file dumps the MIP solution";
    } else if (skip_wants_duals && skip_pricing != PricingMode::fixed) {
      veto = "pricing_mode solves its pricing LP from the MIP";
    } else if (check_on && !served_load_cols.empty()
               && !rep.unserved_guard_ok.value_or(false)
               && !start_serves_relaxation_load(
                   rep,
                   served_load_cols,
                   ms_all_opts.unserved_guard.tolerance.value_or(
                       mip_start_default_floor_tolerance)))
    {
      veto = "the unserved check needs the MIP (start not guarded)";
    }
    if (!veto.empty()) {
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: start within the MIP gap "
          "of the relaxation bound, but the MIP is solved: {}",
          scene().uid(),
          phase().uid(),
          veto);
    } else {
      const auto fixed_t0 = ActiveClock::now();
      const Basis* warm =
          rep.start_basis.has_value() ? &*rep.start_basis : nullptr;
      const auto reused = publish_verified_start(rep.start_obj.value_or(0.0),
                                                 /*mip_optimal=*/true);
      auto pol = reused.has_value()
          ? std::expected<LinearInterface::MipPolishOutcome, Error> {*reused}
          : li.polish_mip_at(rep.start_solution,
                             rep.start_obj.value_or(0.0),
                             /*mip_optimal=*/true,
                             polish_options(),
                             warm);
      const double fixed_s = ActiveClock::seconds_since(fixed_t0);
      if (pol && pol->polished) {
        rep.mip_skipped = true;
        // The LPs solved since fixed the integers: the bound of the MIP is
        // the relaxation's.
        li.set_best_bound(rep.relax_bound);
        m_last_unserved_check_report_.reset();
        if (skip_wants_duals) {
          li.set_last_pricing(PricingOutcome {
              .requested = skip_pricing,
              .applied = PricingMode::fixed,
              .attempted = true,
              .fallback = false,
              .pinned_columns = pol->fixed_columns,
              .status = 0,
              .reason = {},
          });
        }
        SPDLOG_INFO(
            "SystemLP::resolve [scene={} phase={}]: MIP solve SKIPPED — the "
            "verified start is within the MIP gap ({:.4f}%{}) of the "
            "relaxation bound {}{}; its fixed-integer LP ({}, {} column(s) "
            "fixed) "
            "solved in {:.1f}s: objective {} -> {}",
            scene().uid(),
            phase().uid(),
            100.0 * rep.proven_gap_rel.value_or(0.0),
            rep.proven_margin_rel > 0.0
                ? std::format(" + {:.4f}% bound error",
                              100.0 * rep.proven_margin_rel)
                : std::string {},
            confidential_value(rep.relax_bound.value_or(SolverBound {}).value,
                               10),
            rep.relax_bound.value_or(SolverBound {}).approximate ? " (approx)"
                                                                 : "",
            reused.has_value()      ? "the verify LP's solution, reused"
                : pol->no_crossover ? "cold, barrier no crossover"
                : warm != nullptr   ? "warm from the verify basis"
                                    : "cold",
            pol->fixed_columns,
            fixed_s,
            confidential_value(pol->incumbent_obj, 10),
            confidential_value(pol->polished_obj, 10));
        return li.get_status();
      }
      SPDLOG_WARN(
          "SystemLP::resolve [scene={} phase={}]: the fixed-integer LP of the "
          "proven start failed ({}, {:.1f}s) — solving the MIP",
          scene().uid(),
          phase().uid(),
          pol ? std::string_view {"bailed"}
              : std::string_view {pol.error().message},
          fixed_s);
      if (li.mip_fixed()) {
        std::ignore = li.unfix_mip();
      }
      std::ignore = li.set_mip_start(
          rep.start_solution,
          ms_all_opts.inject.effort.value_or(MipStartEffort::solve_fixed));
    }
  }

  // The solve is interruptible by a stop request (InterruptScope armed by
  // the monolithic method); the follow-up LPs below are not, under a
  // graceful stop: `settle_interrupt_for_followup` waits for every
  // interrupted solve to return and clears the interrupt word, so the
  // polish / dual recovery still produce the duals the "stopped, outputs
  // complete" exit code promises.  A fast stop keeps the word raised.
  auto& process_control = ProcessControl::instance();
  const bool forced_mip_fail = ran_mip_start && test_force_mip_fail();
  auto result = [&] -> std::expected<int, Error>
  {
    if (forced_mip_fail) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message = "MIP solve failed (forced by test hook)",
      });
    }
    const ProcessControl::InterruptibleSolve interruptible;
    return li.resolve(budgeted);
  }();
  if (process_control.stop_requested() && solver_interrupt_armed()) {
    std::ignore = process_control.settle_interrupt_for_followup();
  }
  if (forced_mip_fail) {
    // No MIP ran: the last bound is that of a fixed-integer LP.
    li.set_best_bound(std::nullopt);
  }
  // A MIP that ended without a bound of its own is still bounded by its LP
  // relaxation (same rows, fewer restrictions).
  const auto keep_relaxation_bound = [&]
  {
    if (ran_mip_start && m_last_mip_start_report_
        && !li.best_bound().has_value() && li.get_status() != 2)
    {
      li.set_best_bound(m_last_mip_start_report_->relax_bound);
    }
  };
  keep_relaxation_bound();
  if (!result) {
    // The MIP stopped without proving optimality (time / node / memory
    // limit, abort).  When it still holds an incumbent, polish it: the
    // incumbent's continuous part can be far from the best dispatch for
    // its own integer decisions.  The cell stays reported as NON-optimal
    // (the error is returned unchanged in kind; only its message records
    // the polish), and its published objective / primal / duals become
    // those of the fixed-integer LP.
    //
    // A MIP that ends in an error (numerical trouble at the root, say) can
    // lose the start it was given: no incumbent at all.  The verified start
    // is then the best known solution: publish it, never as optimal.
    if ((forced_mip_fail || (!li.is_optimal() && !li.has_mip_incumbent()))
        && ran_mip_start && m_last_mip_start_report_
        && m_last_mip_start_report_->start_verified
        && !m_last_mip_start_report_->start_solution.empty())
    {
      const auto& rep = *m_last_mip_start_report_;
      const double start_obj = rep.start_obj.value_or(0.0);
      if (li.mip_fixed()) {
        std::ignore = li.unfix_mip();
      }
      const auto reused =
          publish_verified_start(start_obj, /*mip_optimal=*/false);
      auto pol = reused.has_value()
          ? std::expected<LinearInterface::MipPolishOutcome, Error> {*reused}
          : li.polish_mip_at(
                rep.start_solution,
                start_obj,
                /*mip_optimal=*/false,
                polish_options(),
                rep.start_basis.has_value() ? &*rep.start_basis : nullptr);
      if (pol && (pol->polished || pol->bailed)) {
        const double obj = pol->polished ? pol->polished_obj : start_obj;
        const auto bound = li.best_bound();
        const auto gap = bound.has_value()
            ? std::format(
                  "{:.4f}% above the {}lower bound",
                  100.0 * (obj - bound->value) / std::max(std::abs(obj), 1.0),
                  bound->approximate ? "approximate " : "")
            : std::string {"no lower bound"};
        SPDLOG_WARN(
            "SystemLP::resolve [scene={} phase={}]: the MIP solve failed "
            "without a solution (status {}): the verified MIP start is kept "
            "as the solution, NOT proven optimal: objective {}, {}",
            scene().uid(),
            phase().uid(),
            result.error().status,
            confidential_value(obj, 10),
            gap);
        result.error().message += std::format(
            " (MIP failed without a solution, verified MIP start kept: "
            "objective {}, {})",
            confidential_value(obj, 6),
            gap);
        return result;
      }
      SPDLOG_WARN(
          "SystemLP::resolve [scene={} phase={}]: the MIP solve failed "
          "without a solution and the fixed-integer LP of the verified MIP "
          "start failed too ({}): no solution",
          scene().uid(),
          phase().uid(),
          pol ? std::string_view {"bailed"}
              : std::string_view {pol.error().message});
      return result;
    }
    if (polish_on) {
      auto pol = li.polish_mip(polish_options());
      if (!pol) {
        SPDLOG_WARN(
            "SystemLP::resolve [scene={} phase={}]: MIP polish after a "
            "non-optimal stop failed: {} (keeping the solver incumbent)",
            scene().uid(),
            phase().uid(),
            pol.error().message);
      } else if (pol->polished) {
        SPDLOG_INFO(
            "SystemLP::resolve [scene={} phase={}]: MIP stopped non-optimal "
            "(status {}) — polished incumbent: objective {} -> {} "
            "({:+.3g}%, {} column(s) fixed{})",
            scene().uid(),
            phase().uid(),
            result.error().status,
            confidential_value(pol->incumbent_obj, 6),
            confidential_value(pol->polished_obj, 6),
            pol->incumbent_obj != 0.0
                ? 100.0 * (pol->polished_obj - pol->incumbent_obj)
                    / std::abs(pol->incumbent_obj)
                : 0.0,
            pol->fixed_columns,
            pol->no_crossover ? ", barrier no crossover" : "");
        result.error().message += std::format(
            " (limit reached, incumbent polished: objective {} -> {})",
            confidential_value(pol->incumbent_obj, 6),
            confidential_value(pol->polished_obj, 6));
      } else if (pol->bailed) {
        SPDLOG_WARN(
            "SystemLP::resolve [scene={} phase={}]: MIP polish after a "
            "non-optimal stop could not solve the fixed-integer LP — "
            "keeping the solver incumbent (objective {}); duals "
            "unavailable",
            scene().uid(),
            phase().uid(),
            confidential_value(pol->incumbent_obj, 6));
      }
    }
    return result;
  }

  // ── Post-MIP unserved-energy check ─────────────────────────────
  //
  // A relative MIP gap accepts any incumbent within `mip_gap × |obj|` of the
  // bound, including one that sheds load a commitment could serve for less
  // than that slack.  Measure the result's unserved energy (beyond the LP
  // relaxation when the MIP-start pipeline solved one) and, while its cost
  // fits inside the gap, re-solve with the gap tightened below it.
  m_last_unserved_check_report_.reset();
  // Under a stop request the tightening re-solves are skipped: they are
  // an optional refinement, and an interrupted re-solve would fail the
  // cell.
  if (check_on && !served_load_cols.empty()
      && !process_control.stop_requested())
  {
    const std::span<const double> relax_ref =
        (ran_mip_start && m_last_mip_start_report_)
        ? std::span<const double> {m_last_mip_start_report_->relax_served_load}
        : std::span<const double> {};
    // The re-solves draw from what is left of the `time_limit` budget (minus
    // the polish reserve), at least `min_retry_time_slice_s` each.
    auto check_opts = budgeted;
    if (solver_options.time_limit.has_value()) {
      const double elapsed = ActiveClock::seconds_since(solve_t0);
      if (const auto remaining =
              remaining_time_limit(solver_options.time_limit, elapsed))
      {
        const double reserve =
            polish_on ? mip_polish_reserve(solver_options.time_limit) : 0.0;
        check_opts.time_limit =
            std::max(*remaining - reserve, min_retry_time_slice_s);
      }
    }
    auto chk = check_unserved_after_mip(li,
                                        check_opts,
                                        ms_all_opts.unserved_check,
                                        served_load_cols,
                                        served_load_dur,
                                        relax_ref);
    if (!chk) {
      return std::unexpected(std::move(chk.error()));
    }
    if (chk->rounds > 0 || chk->accepted_with_unserved) {
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: unserved check: {:.3f} -> "
          "{:.3f} MWh unserved {} after {} tightened re-solve(s){}",
          scene().uid(),
          phase().uid(),
          chk->initial_unserved_mwh,
          chk->final_unserved_mwh,
          chk->relaxation_reference ? "beyond the LP relaxation" : "in total",
          chk->rounds,
          chk->accepted_with_unserved ? " — still inside the MIP gap" : "");
    }
    m_last_unserved_check_report_ = *chk;
    keep_relaxation_bound();  // after a tightened re-solve
  }

  // Cold path: no cache file yet → capture the root LP basis and persist it so
  // the next run loads it and skips the barrier.  Done after a successful solve
  // (the LP carries an optimal basis) and before the dump / dual-recovery
  // passes relax integrality.
  // `root_basis_cache_refresh`: also after a warm solve, so a chain of
  // runs (rolling re-dispatch windows) starts each from the previous one.
  if (rb_enabled
      && (!rb_loaded
          || rb_opts.root_basis_cache_refresh.value_or(DefaultRef<Bool> {
              "monolithic.mip-start", "root-basis-cache-refresh"})))
  {
    const std::filesystem::path rb_path {*rb_opts.root_basis_cache_file};
    if (auto basis = li.get_basis(); basis.has_value()) {
      if (auto saved = save_basis(rb_path, *basis); saved) {
        SPDLOG_INFO(
            "root-basis [scene={} phase={}]: cached to {} ({} cols, {} rows)",
            scene().uid(),
            phase().uid(),
            rb_path.string(),
            basis->num_cols(),
            basis->num_rows());
      } else {
        SPDLOG_WARN("root-basis [scene={} phase={}]: {}",
                    scene().uid(),
                    phase().uid(),
                    saved.error().message);
      }
    } else {
      SPDLOG_WARN(
          "root-basis [scene={} phase={}]: backend produced no basis to cache "
          "(interior-point without crossover, or backend without basis "
          "support)",
          scene().uid(),
          phase().uid());
    }
  }

  // ── Optional: dump the solved integer solution for cross-run reuse ─────
  //
  // Persist this MIP's integer columns so a LATER run can replay them as its
  // start (`mip_start.method=file`).  Done here — after the MIP solve, before
  // the dual-recovery pass relaxes integrality — so `is_integer` still marks
  // the commitment columns.  A failed dump must not fail the solve.
  if (const auto ms_opts = options().mip_start_options();
      ms_opts.dump_file.has_value() && !ms_opts.dump_file->empty()
      && li.has_integer_cols())
  {
    if (auto dumped = dump_integer_solution(li, *ms_opts.dump_file); !dumped) {
      SPDLOG_WARN("SystemLP::resolve [scene={} phase={}]: {}",
                  scene().uid(),
                  phase().uid(),
                  dumped.error().message);
    }
  }

  // ── Fix-integers dual-recovery pass ───────────────────────────────────
  //
  // A MIP solution carries no LP duals (shadow prices) or reduced costs,
  // so a UC run with binary commitment columns would write empty
  // `balance_dual.parquet` and no bus LMPs.  When the caller requested
  // duals and/or reduced costs AND the problem actually contains discrete
  // structure (integer columns and/or SOS2 sets), run the standard
  // recovery technique: pin every integer to its rounded MIP value, pin
  // every SOS-member column to its incumbent value (SOS members are
  // continuous, and the SOS declaration is inert in a pure LP — leaving
  // them free would let the re-solve replace the SOS-feasible incumbent
  // with an arbitrage vertex), relax integrality, and re-solve the
  // resulting pure LP — whose row duals / reduced costs are the correct
  // marginal prices given the committed discrete solution.  The primal
  // stays the MIP primal: integers pinned to their optimal values, SOS
  // supports pinned to the incumbent's segment choice.
  //
  // Gated tightly so pure-LP solves and runs that don't need duals pay
  // nothing: the O(1) `sos2_set_count()` check and the
  // `has_integer_cols()` scan only run when dual/rc output is requested,
  // and `fix_integers_and_resolve` itself is a no-op when no discrete
  // structure exists.  Enable crossover on the follow-up solve so
  // a barrier backend produces clean vertex duals — `automatic` lets CPLEX
  // pick the cheaper of primal/dual crossover (the monolithic dual-recovery
  // pass does not need a specific algorithm, only a basic/vertex solution).
  //
  // With `mip_polish` on (default) the pass runs whether or not duals were
  // requested: it is also the polish of the incumbent — for a MIP solved
  // within its gap the fixed-integer LP can still improve the continuous
  // part of a heuristic incumbent.
  const auto sel = options().write_out();
  const bool wants_duals = has_flag(sel.atoms, OutputFlags::dual)
      || has_flag(sel.atoms, OutputFlags::reduced_cost);
  // ── Post-MIP pricing pass (`model_options.pricing_mode`) ──────────────
  //
  // `fixed` (default) prices ARE the polish duals below.  `relaxed` /
  // `fast_start` solve a separate pricing LP on a clone — BEFORE the
  // polish, which relaxes integrality on the live backend — and publish
  // its duals after the polish, keeping the polished MIP dispatch as the
  // primal.  A failed pricing LP falls back to the fixed prices (warned
  // here, recorded in `pricing.csv`).
  const auto pricing_mode = options().pricing_mode();
  std::optional<LinearInterface::PricingDuals> pricing;
  if (wants_duals && has_discrete && pricing_mode != PricingMode::fixed) {
    pricing = li.solve_pricing_lp(pricing_mode, polish_options());
    if (pricing->outcome.fallback) {
      SPDLOG_WARN(
          "SystemLP::resolve [scene={} phase={}]: pricing_mode={} pricing "
          "LP failed ({}) — falling back to fixed prices",
          scene().uid(),
          phase().uid(),
          enum_name(pricing_mode),
          pricing->outcome.reason);
    }
  }

  if ((wants_duals || polish_on) && has_discrete) {
    const auto polish_t0 = ActiveClock::now();
    // `mip_start.reuse_verify_basis`: when the MIP incumbent carries the
    // verified start's integers, this fixed-integer LP is the verify LP
    // (without the guard floors): re-solve it warm from the verify basis.
    const Basis* reuse_basis =
        (ran_mip_start && m_last_mip_start_report_
         && m_last_mip_start_report_->start_basis.has_value()
         && li.sos2_set_count() == 0)
        ? &*m_last_mip_start_report_->start_basis
        : nullptr;
    const auto reuse_incumbent = [&] -> std::vector<double>
    {
      const bool have_duals = ran_mip_start && m_last_mip_start_report_
          && m_last_mip_start_report_->start_duals.has_value();
      if (reuse_basis == nullptr && !have_duals) {
        return {};
      }
      const auto& start = m_last_mip_start_report_->start_solution;
      const auto sol = li.get_col_sol_raw();
      if (start.size() != sol.size()) {
        return {};
      }
      for (std::size_t j = 0; j < sol.size(); ++j) {
        if (li.is_integer(ColIndex {static_cast<int>(j)})
            && std::round(sol[j]) != std::round(start[j]))
        {
          return {};
        }
      }
      return {sol.begin(), sol.end()};
    }();
    const auto reused = reuse_incumbent.empty()
        ? std::optional<LinearInterface::MipPolishOutcome> {}
        : publish_verified_start(li.get_obj_value(), li.is_optimal());
    const auto solve_final_lp =
        [&] -> std::expected<LinearInterface::MipPolishOutcome, Error>
    {
      if (reused.has_value()) {
        return *reused;
      }
      if (reuse_incumbent.empty() || reuse_basis == nullptr) {
        return li.polish_mip(polish_options());
      }
      return li.polish_mip_at(reuse_incumbent,
                              li.get_obj_value(),
                              li.is_optimal(),
                              polish_options(),
                              reuse_basis);
    };
    auto fix = solve_final_lp();
    if (reused.has_value()) {
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: MIP incumbent = verified "
          "start: the verify LP's solution is the final one (not solved "
          "again)",
          scene().uid(),
          phase().uid());
    } else if (!reuse_incumbent.empty() && reuse_basis != nullptr) {
      SPDLOG_INFO(
          "SystemLP::resolve [scene={} phase={}]: MIP incumbent = verified "
          "start: fixed-integer LP warm from the verify basis",
          scene().uid(),
          phase().uid());
    }
    const double polish_s = ActiveClock::seconds_since(polish_t0);
    if (pricing.has_value()) {
      // Publish the pricing duals (or record the fallback) once the polish
      // has settled the primal.  A failed / bailed polish leaves no duals:
      // `install_pricing_duals` then records a fallback.
      if (!fix) {
        pricing->outcome.applied = PricingMode::fixed;
        pricing->outcome.fallback = true;
        pricing->outcome.reason = "fixed-integer polish failed";
      }
      li.install_pricing_duals(std::move(*pricing));
      if (const auto& po = li.last_pricing(); po.attempted && !po.fallback) {
        SPDLOG_INFO(
            "SystemLP::resolve [scene={} phase={}]: pricing_mode={}: "
            "published pricing-LP duals ({} integer column(s) relaxed, {} "
            "pinned); dispatch = MIP solution",
            scene().uid(),
            phase().uid(),
            enum_name(po.applied),
            po.relaxed_columns,
            po.pinned_columns);
      }
    } else if (wants_duals && fix) {
      li.set_last_pricing(PricingOutcome {
          .requested = pricing_mode,
          .applied = PricingMode::fixed,
          .attempted = fix->fixed_columns > 0 && !fix->bailed,
          .fallback = fix->bailed,
          .pinned_columns = fix->fixed_columns,
          .status = fix->bailed ? -1 : 0,
          .reason = fix->bailed ? std::string {"fixed-integer polish bailed"}
                                : std::string {},
      });
    }
    if (!fix) {
      // The MIP solve already succeeded; a failed dual-recovery re-solve
      // should not fail the whole cell.  Warn and keep the MIP result
      // (duals stay empty, primal is intact).
      SPDLOG_WARN(
          "SystemLP::resolve [scene={} phase={}]: fix-integers dual "
          "recovery re-solve failed: {} (keeping MIP primal, duals "
          "unavailable)",
          scene().uid(),
          phase().uid(),
          fix.error().message);
      return result;  // original MIP status
    }
    if (fix->bailed) {
      // The backend attempted the fixed-LP pass and bailed (no
      // incumbent, fixed-LP failure, or the CPLEX SOS-support
      // verification fired).  The MIP primal is preserved — the
      // backend restored its live state and LinearInterface
      // republished the incumbent — but no duals exist for it:
      // `duals_unavailable()` is latched, so the dual / reduced-cost
      // getters return empty views and the dual-dependent outputs for
      // this cell skip gracefully at write-out.
      SPDLOG_WARN(
          "SystemLP::resolve [scene={} phase={}]: fix-integers dual "
          "recovery bailed — MIP primal preserved; duals / reduced "
          "costs unavailable for this cell (dual-dependent outputs "
          "skipped)",
          scene().uid(),
          phase().uid());
      return result;  // original MIP status, incumbent primal intact
    }
    if (fix->polished) {
      // Log the incumbent vs polished objective.  INFO only when the
      // polish actually moved the objective (a heuristic incumbent of a
      // gap-optimal MIP); a no-op polish stays at DEBUG.
      const double delta = fix->polished_obj - fix->incumbent_obj;
      const double rel = fix->incumbent_obj != 0.0
          ? delta / std::abs(fix->incumbent_obj)
          : delta;
      if (std::abs(rel) > 1e-9) {
        SPDLOG_INFO(
            "SystemLP::resolve [scene={} phase={}]: MIP polish: objective "
            "{} -> {} ({:+.3g}%, {} column(s) fixed, {:.1f}s{})",
            scene().uid(),
            phase().uid(),
            confidential_value(fix->incumbent_obj, 6),
            confidential_value(fix->polished_obj, 6),
            100.0 * rel,
            fix->fixed_columns,
            polish_s,
            fix->no_crossover ? ", barrier no crossover" : "");
      } else if (polish_s >= 1.0) {
        // A no-op polish that still cost noticeable time (the fixed LP of
        // a large UC): say how long, so the stage shows in the run log.
        SPDLOG_INFO(
            "SystemLP::resolve [scene={} phase={}]: fixed-integer LP "
            "(dual recovery{}) re-solved in {:.1f}s, {} integer column(s) "
            "fixed, objective unchanged",
            scene().uid(),
            phase().uid(),
            fix->no_crossover ? ", barrier no crossover" : "",
            polish_s,
            fix->fixed_columns);
      } else {
        SPDLOG_DEBUG(
            "SystemLP::resolve [scene={} phase={}]: fixed {} integer "
            "column(s) and re-solved LP (objective unchanged {:.6g}, "
            "{:.2f}s)",
            scene().uid(),
            phase().uid(),
            fix->fixed_columns,
            fix->polished_obj,
            polish_s);
      }
    }
  }

  return result;
}

int SystemLP::update_lp()
{
  // Trigger an `ensure_backend()` before querying
  // `supports_set_coeff`, which dereferences `m_backend_` directly.
  m_linear_interface_.ensure_backend();
  if (!linear_interface().supports_set_coeff()) {
    return 0;
  }

  // Rebuild collections ONLY when the resident (HasUpdateLP) types this
  // loop iterates were themselves dropped — the memory-limited *full*
  // eviction path (`clear_collections_for_eviction()` on release) flips
  // `m_collections_built_` to false.  Without the rebuild there,
  // `visit_elements` would silently walk EMPTY collections and skip the
  // per-(scene,stage) coefficient updates (seepage, production factors,
  // …) — a silent-wrong-result bug, not a crash.  The rebuild is the
  // optimized flatten (`skip_matrix_build`, no equilibration / labels /
  // stats), ~5-10× cheaper than a full flatten — the CPU side of the
  // bounded-memory trade, paid only when a memory limit forces eviction.
  //
  // Gate on `m_collections_built_`, NOT on
  // `rebuild_collections_if_needed`'s own two-flag check: that helper
  // also fires when only the DISPOSABLE types were dropped (compress
  // mode's `clear_disposable_collections()` keeps `m_collections_built_`
  // true but clears `m_disposable_collections_built_`).  `update_lp`'s
  // `visit_elements` only ever touches HasUpdateLP types — never the
  // disposables — so rehydrating them here every iteration would burn
  // the very allocation compress mode amortises away.  `update_lp`
  // deliberately leaves the disposables dropped; only an explicit
  // `rebuild_collections_if_needed()` (e.g. write-out) revives them.
  // See test_system_lp_lazy_rebuild ("update_lp does NOT rehydrate
  // disposable collections").
  if (!m_collections_built_) {
    rebuild_collections_if_needed();
  }

  int total = 0;

  for (auto&& scenario : scene().scenarios()) {
    for (auto&& stage : phase().stages()) {
      visit_elements(collections(),
                     [&total, this, &scenario, &stage](auto& element) -> bool
                     {
                       using T = std::decay_t<decltype(element)>;
                       if constexpr (HasUpdateLP<T>) {
                         try {
                           total += element.update_lp(*this, scenario, stage);
                         } catch (const std::exception& ex) {
                           SPDLOG_ERROR(
                               "Error updating {} uid={} in LP "
                               "(scenario={}, stage={}): {}",
                               T::Element::class_name,
                               element.uid(),
                               scenario.uid(),
                               stage.uid(),
                               ex.what());
                           throw;
                         }
                       }
                       return true;
                     });
      if (m_operation_runner_ != nullptr) {
        total += m_operation_runner_->update(*this, scenario, stage);
      }
    }
  }

  return total;
}

// Static getters for the process-wide write_out counters defined in
// the anonymous namespace.  Implemented here (rather than inline in
// the header) so the atomics' definition stays in the .cpp TU.
double SystemLP::total_write_ms() noexcept
{
  return write_out_total_ms_counter().load(std::memory_order_relaxed);
}

std::size_t SystemLP::total_write_cells() noexcept
{
  return write_out_cells_counter().load(std::memory_order_relaxed);
}

SystemLP::CollectionStats SystemLP::collection_stats() noexcept
{
  const auto& c = collection_counters();
  return {
      .aperture_resident_cells = c[0].load(std::memory_order_relaxed),
      .aperture_resident_bytes = c[1].load(std::memory_order_relaxed),
      .rebuilds = c[2].load(std::memory_order_relaxed),
      .aperture_state_ram_bytes = c[3].load(std::memory_order_relaxed),
      .aperture_state_disk_bytes = c[4].load(std::memory_order_relaxed),
  };
}

SystemLP::OutputPlanStats SystemLP::output_plan_stats() noexcept
{
  const auto& c = output_plan_counters();
  return {
      .captured = c[0].load(std::memory_order_relaxed),
      .replayed = c[1].load(std::memory_order_relaxed),
      .fallback = c[2].load(std::memory_order_relaxed),
      .bytes = c[3].load(std::memory_order_relaxed),
      .spilled_bytes = c[4].load(std::memory_order_relaxed),
      .kept_cells = c[5].load(std::memory_order_relaxed),
      .kept_bytes = c[6].load(std::memory_order_relaxed),
  };
}

std::array<double, 3> SystemLP::write_stage_ms() noexcept
{
  auto& stages = write_out_stage_ms();
  return {
      stages[0].load(std::memory_order_relaxed),
      stages[1].load(std::memory_order_relaxed),
      stages[2].load(std::memory_order_relaxed),
  };
}

void SystemLP::record_fingerprint_in_manifest() const
{
  if (auto& manifest = RunManifest::instance(); manifest.enabled()) {
    manifest.set_fingerprint(static_cast<int>(scene().uid()),
                             static_cast<int>(phase().uid()),
                             fingerprint_summary_json(fingerprint()));
  }
}

bool has_inflow_bound_rules(const SystemLP::collections_t& collections) noexcept
{
  return std::ranges::any_of(
             std::get<Collection<WaterwayLP>>(collections).elements(),
             &WaterwayLP::has_inflow_rule)
      || std::ranges::any_of(
             std::get<Collection<FlowRightLP>>(collections).elements(),
             &FlowRightLP::has_inflow_rule);
}

bool apply_inflow_bound_rules(const SystemLP::collections_t& collections,
                              LinearInterface& li,
                              const ScenarioLP& scenario,
                              const PhaseLP& phase)
{
  const std::span<const FlowLP> flows {
      std::get<Collection<FlowLP>>(collections).elements(),
  };
  bool row_write = false;
  const auto apply = [&](const auto& coll)
  {
    for (const auto& e : coll.elements()) {
      if (!e.has_inflow_rule()) {
        continue;
      }
      for (const auto& stage : phase.stages()) {
        const auto upd = e.update_inflow_rule(li, flows, scenario, stage);
        row_write = row_write || upd.row_writes > 0;
      }
    }
  };
  apply(std::get<Collection<WaterwayLP>>(collections));
  apply(std::get<Collection<FlowRightLP>>(collections));
  return row_write;
}

}  // namespace gtopt
