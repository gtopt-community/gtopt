/**
 * @file      sddp_boundary_cuts.cpp
 * @brief     Boundary (future-cost) cuts for SDDP — load path.
 * @date      2026-04-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Extracted from `source/sddp_cut_io.cpp`.
 */

#include <algorithm>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/compute/api.h>
#endif
#include <gtopt/as_label.hpp>
#include <gtopt/boundary_cut_reduce.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_stats.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_io_internal.hpp>
#include <gtopt/sddp_types.hpp>  // sddp_boundary_cut_tag
#include <gtopt/strong_index_vector.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{
using namespace gtopt::detail;

namespace
{

/// One row of the boundary-cut file, decoded from the Arrow table.
struct RawBoundaryCut
{
  IterationIndex iteration_index {};
  SceneUid scene_uid {};
  double rhs {};
  // Coefficients in the same order as ``StateColumns`` /
  // ``header_names`` (i.e. file order of the trailing state-var
  // columns).  Null cells are read as 0.
  std::vector<double> coeffs;
  /// Feasibility row (no α): `Σ −coeffᵣ·xᵣ ≥ rhs`.
  bool feasibility {false};
};

[[nodiscard]] BoundaryCutRow bc_reduce_row(const RawBoundaryCut& rc)
{
  return BoundaryCutRow {
      .iteration = static_cast<int>(rc.iteration_index.value_of()),
      .plane = static_cast<int>(value_of(rc.scene_uid)),
      .rhs = rc.rhs,
      .coeffs = rc.coeffs,
  };
}

/// Iterations listed in a log line (the first few, then "...").
[[nodiscard]] std::string bc_iteration_list(std::span<const int> iters)
{
  constexpr std::size_t max_listed = 8;
  std::string out;
  for (std::size_t i = 0; i < iters.size() && i < max_listed; ++i) {
    out += std::format("{}{}", i == 0 ? "" : ",", iters[i]);
  }
  if (iters.size() > max_listed) {
    out += ",...";
  }
  return out;
}

/// `BoundaryCutsMode::average`: replace the optimality rows of
/// @p raw_cuts by one equal-weight average cut per complete iteration
/// (feasibility rows are kept as they are).
void average_raw_boundary_cuts(std::vector<RawBoundaryCut>& raw_cuts,
                               const std::string& filepath)
{
  std::vector<BoundaryCutRow> rows;
  rows.reserve(raw_cuts.size());
  for (const auto& rc : raw_cuts) {
    if (!rc.feasibility) {
      rows.push_back(bc_reduce_row(rc));
    }
  }
  const auto avg = average_boundary_cuts(rows);
  std::erase_if(raw_cuts,
                [](const RawBoundaryCut& rc) { return !rc.feasibility; });
  // The averaged cut carries the smallest plane uid as its `scene`; it is
  // broadcast like `combined`, so the value only names the cut.
  const auto plane0 = rows.empty()
      ? SceneUid {}
      : make_uid<Scene>(
            std::ranges::min(rows, {}, &BoundaryCutRow::plane).plane);
  for (const auto& cut : avg.cuts) {
    raw_cuts.push_back(RawBoundaryCut {
        .iteration_index = IterationIndex {cut.iteration},
        .scene_uid = plane0,
        .rhs = cut.rhs,
        .coeffs = cut.coeffs,
    });
  }
  if (!avg.skipped_iterations.empty()) {
    SPDLOG_INFO(
        "Boundary cuts (average) {}: skipped {} incomplete iteration(s) "
        "(a plane missing or duplicated): {}",
        filepath,
        avg.skipped_iterations.size(),
        bc_iteration_list(avg.skipped_iterations));
  }
  if (avg.cuts.empty() && !rows.empty()) {
    SPDLOG_WARN(
        "Boundary cuts (average) {}: no iteration holds one cut of every "
        "one of the {} planes -- no optimality cut is installed",
        filepath,
        avg.num_planes);
  } else {
    SPDLOG_INFO(
        "Boundary cuts (average) {}: {} plane cuts over N={} planes -> {} "
        "averaged cut(s), weight 1/N each",
        filepath,
        rows.size(),
        avg.num_planes,
        avg.cuts.size());
  }
}

/// Terminal state columns of the file's state headers, for every end state
/// the cuts price: `cols[scene][scenario][header]`.  Every scenario of a
/// scene ends in its own state, so a cut is one row per scenario.
/// `nullopt` = the model has no such state.
using StateColumns = std::vector<std::optional<ColIndex>>;
using SceneStateColumns =
    StrongIndexVector<SceneIndex, std::vector<StateColumns>>;

/// Terminal state column of element (@p cname, @p uid) in the @p k-th
/// active scenario of scene @p si.
///
/// The match is the LAST stage's state of the last phase: a multi-stage
/// last phase (always the case for the monolithic single-phase LP)
/// registers one `efin` per stage, and the terminal FCF prices the
/// end-of-horizon volume, not the first stage's.
[[nodiscard]] std::optional<ColIndex> bc_state_col(const SimulationLP& sim,
                                                   SceneIndex si,
                                                   std::size_t k,
                                                   std::string_view cname,
                                                   Uid uid)
{
  const auto match = [](std::string_view col)
  { return is_final_state_col(col); };
  const auto last_phase = sim.last_phase_index();
  const auto& scenarios = sim.scenes()[si].scenarios();
  if (scenarios.size() <= 1) {
    return find_phase_state_col(sim, si, last_phase, cname, uid, match);
  }
  return find_phase_state_col(
      sim,
      si,
      last_phase,
      cname,
      uid,
      match,
      scenarios[SceneScenarioIndex {static_cast<Index>(k)}].uid());
}

/// `BoundaryCutFilter::dominated`: drop the optimality rows of
/// @p raw_cuts that are dominated within their α target group over the
/// box of the terminal state columns.
void filter_raw_boundary_cuts(std::vector<RawBoundaryCut>& raw_cuts,
                              PlanningLP& planning_lp,
                              const SceneStateColumns& state_cols,
                              std::size_t num_states,
                              bool per_uid_groups,
                              const std::string& filepath)
{
  const auto& sim = planning_lp.simulation();
  const auto last_phase = sim.last_phase_index();

  // Box: the terminal-phase LP bounds of each state column, in physical
  // units, the union over the scenes and their scenarios (a larger box only
  // keeps more cuts).
  // A column the model does not have carries zeroed coefficients: [0, 0].
  constexpr double inf = std::numeric_limits<double>::infinity();
  StateBox box {
      .low = std::vector<double>(num_states, 0.0),
      .upp = std::vector<double>(num_states, 0.0),
  };
  std::vector<bool> seen(num_states, false);
  std::string solver_name;
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    const auto& li = planning_lp.system(si, last_phase).linear_interface();
    if (solver_name.empty()) {
      solver_name = std::string {li.solver_name()};
    }
    const auto low = li.get_col_low();
    const auto upp = li.get_col_upp();
    const auto low_raw = li.get_col_low_raw();
    const auto upp_raw = li.get_col_upp_raw();
    for (const auto& scenario_cols : state_cols[si]) {
      for (std::size_t ci = 0; ci < num_states; ++ci) {
        const auto& col_opt = scenario_cols[ci];
        if (!col_opt.has_value()) {
          continue;
        }
        const auto col = col_opt.value();
        const auto idx = static_cast<std::size_t>(col);
        const double lo = li.is_neg_inf(low_raw[idx]) ? -inf : low[col];
        const double hi = li.is_pos_inf(upp_raw[idx]) ? inf : upp[col];
        box.low[ci] = seen[ci] ? std::min(box.low[ci], lo) : lo;
        box.upp[ci] = seen[ci] ? std::max(box.upp[ci], hi) : hi;
        seen[ci] = true;
      }
    }
  }

  // Group the optimality rows: key = plane / scene uid, or one group.
  std::map<int, std::vector<std::size_t>> groups;
  for (std::size_t i = 0; i < raw_cuts.size(); ++i) {
    if (raw_cuts[i].feasibility) {
      continue;
    }
    const int key =
        per_uid_groups ? static_cast<int>(value_of(raw_cuts[i].scene_uid)) : 0;
    groups[key].push_back(i);
  }

  const auto& solver_opts = planning_lp.options().solver_options();
  std::vector<bool> drop(raw_cuts.size(), false);
  DominanceFilterStats total;
  for (const auto& [key, idx] : groups) {
    std::vector<BoundaryCutRow> rows;
    rows.reserve(idx.size());
    for (const auto i : idx) {
      rows.push_back(bc_reduce_row(raw_cuts[i]));
    }
    const auto res = filter_dominated_cuts(rows, box, solver_name, solver_opts);
    std::vector<bool> keep(idx.size(), false);
    for (const auto k : res.keep) {
      keep[k] = true;
    }
    for (std::size_t k = 0; k < idx.size(); ++k) {
      drop[idx[k]] = !keep[k];
    }
    const auto& st = res.stats;
    SPDLOG_INFO(
        "Boundary cuts (cut_filter=dominated) {} group {}: {} cuts, {} "
        "duplicate(s) merged, {} dominated removed, {} kept ({} LPs, {} "
        "not optimal -> kept)",
        filepath,
        per_uid_groups ? std::format("scene={}", key) : std::string {"all"},
        st.before,
        st.duplicates,
        st.dominated,
        st.kept,
        st.lp_solves,
        st.lp_not_optimal);
    total.before += st.before;
    total.duplicates += st.duplicates;
    total.dominated += st.dominated;
    total.kept += st.kept;
  }
  std::vector<RawBoundaryCut> kept_cuts;
  kept_cuts.reserve(raw_cuts.size());
  for (std::size_t i = 0; i < raw_cuts.size(); ++i) {
    if (!drop[i]) {
      kept_cuts.push_back(std::move(raw_cuts[i]));
    }
  }
  raw_cuts = std::move(kept_cuts);
  SPDLOG_INFO(
      "Boundary cuts (cut_filter=dominated) {}: {} group(s), {} cuts -> {} "
      "kept ({} duplicates, {} dominated)",
      filepath,
      groups.size(),
      total.before,
      total.kept,
      total.duplicates,
      total.dominated);
}

/// The terms of one state variable that the model cannot hold: how many
/// cuts name it and the range of their coefficients (units of the file).
struct DroppedCutTerm
{
  std::size_t cuts {0};
  double lowest {std::numeric_limits<double>::infinity()};
  double highest {-std::numeric_limits<double>::infinity()};

  constexpr void add(double coeff) noexcept
  {
    ++cuts;
    lowest = std::min(lowest, coeff);
    highest = std::max(highest, coeff);
  }
};

/// True when the cut header (`Reservoir:<name>` or `<name>`) names a
/// reservoir without a volume state: a cyclic pond (`daily_cycle`, or
/// `use_state_variable = false`) ends every stage where it started, so no
/// future cost depends on it.
[[nodiscard]] bool bc_is_stateless_reservoir(const System& system,
                                             std::string_view header)
{
  const auto colon = header.find(':');
  if (colon != std::string_view::npos
      && header.substr(0, colon) != Reservoir::class_name.full_name())
  {
    return false;
  }
  const auto name =
      colon == std::string_view::npos ? header : header.substr(colon + 1);
  return std::ranges::any_of(system.reservoir_array,
                             [name](const auto& r)
                             {
                               return r.name == name
                                   && (r.daily_cycle.value_or(false)
                                       || !r.use_state_variable.value_or(true));
                             });
}

}  // namespace

[[nodiscard]] auto load_boundary_cuts_csv(
    PlanningLP& planning_lp,
    const std::string& filepath,
    const SDDPOptions& options,
    [[maybe_unused]] const LabelMaker& label_maker,
    [[maybe_unused]] const StrongIndexVector<
        SceneIndex,
        StrongIndexVector<PhaseIndex, PhaseStateInfo>>& scene_phase_states)
    -> std::expected<CutLoadResult, Error>
{
  // ── Mode check ────────────────────────────────────────────────
  const auto mode = options.boundary_cuts_mode;
  if (mode == BoundaryCutsMode::noload) {
    SPDLOG_INFO("SDDP: boundary cuts mode is 'noload' -- skipping");
    return CutLoadResult {};
  }

  const bool separated = (mode == BoundaryCutsMode::separated);
  // PLP-literal φ-expectation: the CSV `scene` column is a PLANE
  // HYDROLOGY index j (PLP `ISimul`, `leeplaem.f`) — NOT a gtopt scene
  // UID.  Each cut is broadcast onto `varphi_{rank(j)}` in EVERY
  // scene's terminal LP at FULL magnitude (the CSV must be RAW — the
  // converter's `1/NVarPhi` pre-division only applies to the
  // separated/combined emission; see `planos_writer.py`).  Requires
  // `register_alpha_variables` to have laid down NVarPhi terminal φ
  // columns, which `SDDPMethod::initialize_solver` arranges via the
  // `boundary_cut_scene_count` pre-scan of the SAME file.
  const bool phi = (mode == BoundaryCutsMode::phi_expectation);
  // Terminal-phase multicut: the boundary cut for source scenario
  // `rc.scene_uid` is broadcast onto `varphi_{source}` in EVERY scene's
  // terminal LP — the horizon analogue of the intermediate-phase multicut
  // routing in share_cuts_for_phase.  Requires register_alpha_variables to
  // have laid down N terminal α columns, which it does iff
  // boundary_cut_sharing == multicut.  (Rejected up front under
  // `phi_expectation` — the terminal layout is the φ one.)
  const bool multicut = !phi
      && (options.boundary_cut_sharing == BoundaryCutSharingMode::multicut);

  try {
    // ── Read the cut file (CSV or Parquet) as an Arrow table ─────
    // `read_boundary_cuts_table` is the one reader of the boundary-cut
    // file: the Arrow CSV reader for a CSV (iteration / scene int32, rhs
    // float64 pinned; state columns inferred and cast to float64 below),
    // the Parquet cut reader for a certified / internal Parquet cut file
    // — same column layout either way, so the loader below is
    // format-independent.
    const bool parquet = cuts::is_parquet_file(filepath);
    // `FutureCost.load_feasibility_cuts` (default false): feasibility rows
    // (no α) are installed as state constraints, else skipped.
    const auto* fc_opts = gtopt::active_future_cost(planning_lp);
    const bool load_feas = (fc_opts != nullptr)
        && fc_opts->load_feasibility_cuts.value_or(
            DefaultRef<Bool> {"future-cost", "load-feasibility-cuts"});
    auto maybe_table = read_boundary_cuts_table(filepath, load_feas);
    if (!maybe_table) {
      return std::unexpected(Error {
          .code = ErrorCode::FileIOError,
          .message = std::format("Cannot read boundary cuts file {}: {}",
                                 filepath,
                                 maybe_table.error()),
      });
    }
    // The file actually read: `x.csv` may resolve to `x.csv.zst`.
    record_input_file(manifest_role::boundary_cuts,
                      parquet ? filepath : resolve_csv_file(filepath).string(),
                      parquet ? "parquet" : "csv");
    const auto& table = *maybe_table;
    const auto schema = table->schema();

    // Extract header names from the Arrow schema, preserving file
    // order.  These drive both the layout-detection branch
    // (``has_iteration_col``) and the per-column state-variable
    // lookup below.
    std::vector<std::string> headers;
    headers.reserve(static_cast<std::size_t>(schema->num_fields()));
    for (ColumnIndex i = 0; i < schema->num_fields(); ++i) {
#if GTOPT_USE_ARROW
      headers.push_back(schema->field(i)->name());
#else
      headers.push_back(schema->field(i).name);
#endif
    }

    // Leading metadata columns: `[phase,][iteration,]scene,[type,]rhs`.
    const int state_var_start = boundary_cut_state_start(*schema);
    const bool has_iteration_col = std::ranges::contains(
        std::span(headers).first(static_cast<std::size_t>(state_var_start)),
        std::string {"iteration"});

    if (state_var_start < 2
        || std::cmp_less(headers.size(), state_var_start + 1))
    {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "Boundary cuts CSV must have at least {} columns "
              "([name,][iteration,]scene,[type,]rhs,<state_vars>); got {}",
              std::max(state_var_start, 2) + 1,
              headers.size()),
      });
    }
    // Input-bomb guard (audit 2026-12, P1): the file CONTENT is already
    // capped by the reader, but a small file of tiny rows still
    // materialises one heap-allocated coefficient vector per row below —
    // refuse with a clean error instead of OOM-ing the planner.
    if (auto why = boundary_cut_table_problem(
            table->num_rows(),
            static_cast<std::size_t>(std::ssize(headers) - state_var_start));
        !why.empty())
    {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format("Boundary cuts CSV {}: {}", filepath, why),
      });
    }

    // Per-row feasibility flags from the optional `type` column.
    auto feas_flags = boundary_cut_feasibility_flags(*table);
    if (!feas_flags) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message =
              std::format("Boundary cuts {}: {}", filepath, feas_flags.error()),
      });
    }

    // ── Determine last phase and build name->column mapping ─────
    const auto& sim = planning_lp.simulation();
    const auto num_scenes = sim.scene_count();
    const auto last_phase = sim.last_phase_index();

    // Build scene UID -> SceneIndex lookup (for "separated" mode)
    std::unordered_map<SceneUid, SceneIndex, std::hash<SceneUid>>
        scene_uid_to_index;
    map_reserve(scene_uid_to_index, static_cast<std::size_t>(num_scenes));
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      scene_uid_to_index[sim.uid_of(si)] = si;
    }

    // Build element-name -> uid lookup from the System.
    const auto& sys = planning_lp.planning().system;

    std::unordered_map<std::string, std::pair<std::string_view, Uid>>
        name_to_class_uid;
    map_reserve(name_to_class_uid,
                sys.junction_array.size() + sys.battery_array.size()
                    + sys.reservoir_array.size()
                    + sys.volume_right_array.size());
    for (const auto& junc : sys.junction_array) {
      name_to_class_uid[junc.name] = {"Junction", junc.uid};
    }
    for (const auto& bat : sys.battery_array) {
      name_to_class_uid[bat.name] = {"Battery", bat.uid};
    }
    // Hydro reservoirs are state variables in every CEN-style SDDP
    // case (the dominant boundary-cut state column).  Without this
    // entry, the lookup at lines below misses on ``Reservoir:<name>``
    // headers, the loader reports "state variable not found", and
    // either the row is skipped (``skip_cut``) or the coefficient is
    // silently zeroed (``skip_coeff``) — both modes drop information
    // that the upstream PLP solver intended to ship.  Captured by
    // ``test_sddp_boundary_cuts_reservoir_name_map.cpp``.
    for (const auto& rsv : sys.reservoir_array) {
      name_to_class_uid[rsv.name] = {"Reservoir", rsv.uid};
    }
    // VolumeRights are Tilmant "dummy reservoir" SDDP couplers (default
    // ``use_state_variable = true``) and register the same storage
    // ``efin`` state variable — so ``VolumeRight:<name>`` cut columns
    // (incl. the irrigation economy accumulators) must resolve too.
    // Captured by ``test_sddp_boundary_cuts_volume_right.cpp``.
    for (const auto& vr : sys.volume_right_array) {
      name_to_class_uid[vr.name] = {"VolumeRight", vr.uid};
    }

    // For each state-variable header column, find the corresponding LP
    // columns in the last phase: one per scene and scenario.

    const auto num_state_cols = std::ssize(headers) - state_var_start;
    const auto num_states = static_cast<std::size_t>(num_state_cols);
    SceneStateColumns scene_state_cols(static_cast<std::size_t>(num_scenes));
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      const auto n_scenarios =
          std::max<std::size_t>(sim.scenes()[si].scenarios().size(), 1);
      // Never price the end state of the first scenario only: the caller
      // must have registered one α set per scenario.
      if (n_scenarios > 1 && sim.terminal_alpha_scenarios(si) != n_scenarios) {
        return std::unexpected(Error {
            .code = ErrorCode::InternalError,
            .message = std::format(
                "Boundary cuts {}: scene {} holds {} scenarios but its last "
                "phase has {} set(s) of future-cost columns (one per "
                "scenario is needed)",
                filepath,
                sim.uid_of(si),
                n_scenarios,
                sim.terminal_alpha_scenarios(si)),
        });
      }
      scene_state_cols[si].assign(n_scenarios, StateColumns(num_states));
    }
    // Whether the model has the state (in some scene).
    std::vector<bool> state_known(num_states, false);
    std::vector<std::string> header_names;
    header_names.reserve(num_state_cols);

    for (auto hi = static_cast<std::size_t>(state_var_start);
         hi < headers.size();
         ++hi)
    {
      const auto& hdr = headers[hi];

      // Parse "ClassName:ElementName" or plain "ElementName"
      std::string_view class_filter;
      std::string element_name;
      if (const auto colon = hdr.find(':'); colon != std::string::npos) {
        class_filter = std::string_view(hdr).substr(0, colon);
        element_name = hdr.substr(colon + 1);
      } else {
        element_name = hdr;
      }

      // Look up element name -> (class_name, uid)
      if (const auto it = name_to_class_uid.find(element_name);
          it != name_to_class_uid.end())
      {
        const auto& [cname, elem_uid] = it->second;
        if (!class_filter.empty() && class_filter != cname) {
          SPDLOG_WARN(
              "Boundary cuts: header '{}' class '{}' does "
              "not match element '{}' class '{}'; skipping",
              hdr,
              class_filter,
              element_name,
              cname);
        } else {
          // Match (class, uid, col_name=='efin') — class is part of
          // the key.  Without it, two classes with the same uid
          // (e.g. Junction:j_up and Reservoir:rsv1 both at uid=1 in
          // the 3-phase test fixture) would race for the first match
          // by uid alone, silently substituting a column from the
          // wrong class.  In particular, plain Junctions don't
          // register `efin` state variables (only Reservoir/Battery
          // do), so a header `j_up` would resolve to Reservoir:1's
          // column under the bare-uid match — surprising the caller
          // who asked for a junction.  Class-aware match makes the
          // resolution intent-faithful: when the requested class has
          // no state variable, the column stays nullopt and the
          // missing-coefficient handling (skip_coeff or skip_cut)
          // takes over.
          //
          const auto ci = header_names.size();
          for (auto&& [si, scenario_cols] :
               enumerate<SceneIndex>(scene_state_cols))
          {
            for (std::size_t k = 0; k < scenario_cols.size(); ++k) {
              const auto col = bc_state_col(sim, si, k, cname, elem_uid);
              scenario_cols[k][ci] = col;
              state_known[ci] = state_known[ci] || col.has_value();
            }
          }
        }
      }

      header_names.push_back(hdr);
    }

    // ── Pre-scan: pull typed columns from the Arrow Table ────────
    // ``RawBoundaryCut`` no longer carries a ``name`` field (the CSV
    // leading-name column was retired in 2026-05).  Coefficients live
    // in ``coeffs`` indexed by (cut, state_col) — chunked-array
    // friendly so an Arrow Table with multiple record batches still
    // works without forcing a single big copy.
#if GTOPT_USE_ARROW
    const auto iteration_col =
        has_iteration_col ? table->GetColumnByName("iteration") : nullptr;
    const auto scene_col = table->GetColumnByName("scene");
    const auto rhs_col = table->GetColumnByName("rhs");
#else
    const auto iteration_col =
        has_iteration_col ? table->get_column("iteration") : nullptr;
    const auto scene_col = table->get_column("scene");
    const auto rhs_col = table->get_column("rhs");
#endif
    if (!scene_col || !rhs_col || (has_iteration_col && !iteration_col)) {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message =
              std::format("Boundary cuts CSV {}: missing required column "
                          "(iteration/scene/rhs)",
                          filepath),
      });
    }

    // Resolve the per-state-variable ChunkedArray pointers once; they
    // mirror ``header_names`` 1-to-1 (one entry per trailing state
    // header), including ``nullptr`` for headers Arrow somehow failed
    // to surface (defensive — should not happen with valid CSV).
    std::vector<ArrowChunkedArray> state_cols;
    state_cols.reserve(static_cast<std::size_t>(num_state_cols));
    for (auto hi = static_cast<std::size_t>(state_var_start);
         hi < headers.size();
         ++hi)
    {
#if GTOPT_USE_ARROW
      auto col = table->GetColumnByName(headers[hi]);
#else
      auto col = table->get_column(headers[hi]);
#endif
      if (!col) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format("Boundary cuts CSV {}: missing column "
                                   "'{}' on the Arrow Table",
                                   filepath,
                                   headers[hi]),
        });
      }
      state_cols.push_back(std::move(col));
    }

    // State-variable columns may be int32 or float64 depending on
    // input data; cast each to float64 so the downstream extraction is
    // uniform.
    for (auto& col : state_cols) {
#if GTOPT_USE_ARROW
      if (col->type()->id() != arrow::Type::DOUBLE) {
        arrow::compute::CastOptions opts;
        opts.to_type = arrow::float64();
        auto cast_result = arrow::compute::Cast(col, opts);
        if (!cast_result.ok()) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message =
                  std::format("Boundary cuts CSV {}: cannot cast a state "
                              "column to float64: {}",
                              filepath,
                              cast_result.status().ToString()),
          });
        }
        col = cast_result.ValueUnsafe().chunked_array();
      }
#else
      auto cast_result = cast_chunked(col, ColumnType::float64);
      if (!cast_result) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format("Boundary cuts CSV {}: cannot cast a state "
                                   "column to float64: {}",
                                   filepath,
                                   cast_result.error()),
        });
      }
      col = std::move(*cast_result);
#endif
    }

    const auto nrows = table->num_rows();
    std::vector<RawBoundaryCut> raw_cuts;
    raw_cuts.reserve(static_cast<std::size_t>(nrows));

    // Arrow ChunkedArrays may be split into multiple chunks (for
    // large files); chunk-walk every column in lockstep to recover
    // the per-row tuple without forcing a Table → contiguous copy.
    std::int64_t row_global = 0;
    const auto n_chunks = scene_col->num_chunks();
    for (ChunkIndex chunk_i = 0; chunk_i < n_chunks; ++chunk_i) {
#if GTOPT_USE_ARROW
      const auto scene_arr = std::dynamic_pointer_cast<arrow::Int32Array>(
          scene_col->chunk(chunk_i));
      const auto rhs_arr = std::dynamic_pointer_cast<arrow::DoubleArray>(
          rhs_col->chunk(chunk_i));
      std::shared_ptr<arrow::Int32Array> iter_arr;
      if (iteration_col) {
        iter_arr = std::dynamic_pointer_cast<arrow::Int32Array>(
            iteration_col->chunk(chunk_i));
      }
      if (!scene_arr || !rhs_arr || (iteration_col && !iter_arr)) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format("Boundary cuts CSV {}: unexpected "
                                   "column types — schema mismatch",
                                   filepath),
        });
      }

      const auto chunk_rows = scene_arr->length();
      for (int64_t i = 0; i < chunk_rows; ++i) {
        IterationIndex iteration_index {};
        if (iter_arr && iter_arr->IsValid(i)) {
          iteration_index = IterationIndex {iter_arr->Value(i)};
        }
        const SceneUid scene_uid = make_uid<Scene>(scene_arr->Value(i));
        const double rhs = rhs_arr->Value(i);

        // Pull per-state-column value; null becomes NaN so the
        // downstream "non-zero coefficient on missing column" check
        // treats it as zero (no warning, no skip) which mirrors the
        // legacy "empty token" behaviour.
        std::vector<double> coeffs;
        coeffs.reserve(state_cols.size());
        for (const auto& col : state_cols) {
          const auto chunk_arr = std::dynamic_pointer_cast<arrow::DoubleArray>(
              col->chunk(chunk_i));
          if (chunk_arr && chunk_arr->IsValid(i)) {
            coeffs.push_back(chunk_arr->Value(i));
          } else {
            coeffs.push_back(0.0);
          }
        }
#else
      const auto scene_arr =
          std::dynamic_pointer_cast<Int32Array>(scene_col->chunk(chunk_i));
      const auto rhs_arr =
          std::dynamic_pointer_cast<DoubleArray>(rhs_col->chunk(chunk_i));
      ArrowInt32Array iter_arr;
      if (iteration_col) {
        iter_arr = std::dynamic_pointer_cast<Int32Array>(
            iteration_col->chunk(chunk_i));
      }
      if (!scene_arr || !rhs_arr || (iteration_col && !iter_arr)) {
        return std::unexpected(Error {
            .code = ErrorCode::InvalidInput,
            .message = std::format("Boundary cuts CSV {}: unexpected "
                                   "column types — schema mismatch",
                                   filepath),
        });
      }

      const auto chunk_rows = scene_arr->length();
      for (std::int64_t i = 0; i < chunk_rows; ++i) {
        IterationIndex iteration_index {};
        if (iter_arr && !iter_arr->is_null(i)) {
          iteration_index = IterationIndex {iter_arr->value(i)};
        }
        const SceneUid scene_uid = make_uid<Scene>(scene_arr->value(i));
        const double rhs = rhs_arr->value(i);

        std::vector<double> coeffs;
        coeffs.reserve(state_cols.size());
        for (const auto& col : state_cols) {
          const auto chunk_arr =
              std::dynamic_pointer_cast<DoubleArray>(col->chunk(chunk_i));
          if (chunk_arr && !chunk_arr->is_null(i)) {
            coeffs.push_back(chunk_arr->value(i));
          } else {
            coeffs.push_back(0.0);
          }
        }
#endif

        const auto ridx = static_cast<std::size_t>(row_global);
        raw_cuts.push_back(RawBoundaryCut {
            .iteration_index = iteration_index,
            .scene_uid = scene_uid,
            .rhs = rhs,
            .coeffs = std::move(coeffs),
            .feasibility = ridx < feas_flags->size() && (*feas_flags)[ridx],
        });
        ++row_global;
      }
    }
    (void)row_global;

    // Feasibility rows: installed only under
    // `FutureCost.load_feasibility_cuts`; otherwise dropped here, so the
    // LP is the one without them (the behaviour before the option).
    const auto n_feas_rows = std::ranges::count_if(
        raw_cuts, [](const RawBoundaryCut& rc) { return rc.feasibility; });
    if (n_feas_rows > 0 && !load_feas) {
      std::erase_if(raw_cuts,
                    [](const RawBoundaryCut& rc) { return rc.feasibility; });
      SPDLOG_WARN(
          "Boundary cuts {}: {} feasibility row(s) skipped "
          "(FutureCost.load_feasibility_cuts = false)",
          filepath,
          n_feas_rows);
    }

    // ── φ-expectation: plane-hydrology → column-rank map ──────────
    // Built from the FULL row set (before the max_iterations filter
    // below) so it matches the `boundary_cut_scene_count` pre-scan
    // that sized the terminal φ layout in `register_alpha_variables`:
    // both read the same file, and the rank is the plane uid's position
    // in the sorted distinct `scene` values.  A plane whose cuts are
    // all filtered out keeps its (cut-less) φ_j column pinned at 0 —
    // its cost-to-go contribution degrades to 0 rather than shifting
    // every other plane's column index.
    std::unordered_map<SceneUid, std::size_t, std::hash<SceneUid>> plane_rank;
    if (phi) {
      std::set<SceneUid> plane_uids;
      for (const auto& rc : raw_cuts) {
        if (!rc.feasibility) {
          plane_uids.insert(rc.scene_uid);
        }
      }
      map_reserve(plane_rank, plane_uids.size());
      std::size_t rank = 0;
      for (const auto uid : plane_uids) {
        plane_rank.emplace(uid, rank++);
      }
      SPDLOG_INFO(
          "SDDP boundary cuts (phi_expectation): {} plane hydrologies "
          "(NVarPhi), {} raw cuts, each varphi_j priced p_s/NVarPhi",
          plane_rank.size(),
          raw_cuts.size());
    }

    // ── Filter by FutureCost.iteration_limit ────────────────────
    const auto max_iters = options.boundary_max_iterations;
    if (max_iters > 0 && has_iteration_col) {
      std::set<int> distinct_iters;
      for (const auto& rc : raw_cuts) {
        distinct_iters.insert(rc.iteration_index);
      }
      if (std::cmp_greater(distinct_iters.size(), max_iters)) {
        std::set<int> keep_iters;
        auto it = distinct_iters.end();
        for (int i = 0; i < max_iters; ++i) {
          --it;
          keep_iters.insert(*it);
        }
        std::erase_if(raw_cuts,
                      [&keep_iters](const RawBoundaryCut& rc)
                      { return !keep_iters.contains(rc.iteration_index); });
        SPDLOG_INFO(
            "Boundary cuts: iteration_limit={} keeps the cuts of the "
            "last {} source iterations ({} cuts)",
            max_iters,
            keep_iters.size(),
            raw_cuts.size());
      }
    }

    // ── Missing state variables ─────────────────────────────────
    // A coefficient on a state column the model does not have:
    // `skip_cut` drops the row, `skip_coeff` drops the coefficient (zeroed
    // here, so the average / dominance tests below see the cut that is
    // installed).  Runs BEFORE `average`, so a plane cut dropped here
    // makes its iteration incomplete instead of biasing the average.
    const auto missing_mode = options.missing_cut_var_mode;
    int cuts_skipped = 0;
    std::map<std::size_t, DroppedCutTerm> dropped_terms;
    // A cyclic pond is not a state: the cuts do not carry its coefficient.
    std::map<std::size_t, DroppedCutTerm> stateless_terms;
    std::vector<bool> stateless(num_states, false);
    for (std::size_t ci = 0; ci < num_states; ++ci) {
      stateless[ci] = !state_known[ci]
          && bc_is_stateless_reservoir(planning_lp.planning().system,
                                       header_names[ci]);
    }
    std::erase_if(
        raw_cuts,
        [&](RawBoundaryCut& rc)
        {
          bool has_missing = false;
          const auto ncoeffs = std::min(num_states, rc.coeffs.size());
          for (std::size_t ci = 0; ci < ncoeffs; ++ci) {
            const double v = rc.coeffs[ci];
            if (state_known[ci] || v == 0.0) {
              continue;
            }
            rc.coeffs[ci] = 0.0;
            if (stateless[ci]) {
              stateless_terms[ci].add(v);
              continue;
            }
            has_missing = true;
            dropped_terms[ci].add(v);
          }
          if (has_missing && missing_mode == MissingCutVarMode::skip_cut) {
            ++cuts_skipped;
            return true;
          }
          return false;
        });

    for (const auto& [ci, term] : stateless_terms) {
      SPDLOG_INFO(
          "Boundary cuts: '{}' is cyclic (no volume state): its coefficient "
          "is ignored in {} cut(s)",
          header_names[ci],
          term.cuts);
    }
    for (const auto& [ci, term] : dropped_terms) {
      SPDLOG_WARN(
          "Boundary cuts: state variable '{}' not found in the current model; "
          "{} cut(s) have a coefficient on it ({:.6g} to {:.6g}): {} "
          "(missing_cut_var_mode = {})",
          header_names[ci],
          term.cuts,
          term.lowest,
          term.highest,
          missing_mode == MissingCutVarMode::skip_cut
              ? "the cuts are dropped"
              : "the coefficient is dropped",
          enum_name(missing_mode));
    }

    // ── `average`: one equal-weight cut per complete iteration ──────
    if (mode == BoundaryCutsMode::average) {
      average_raw_boundary_cuts(raw_cuts, filepath);
    }

    // ── `cut_filter = dominated`: drop the cuts dominated on the box ─
    if (options.boundary_cut_filter == BoundaryCutFilter::dominated) {
      // α target groups: per plane (phi_expectation), per source scene
      // (multicut), per destination scene (separated); one group for the
      // broadcast modes (combined / average).  Every cut of a group is
      // installed with the same weight on the same α, so dominance in the
      // file's units is dominance on the LP.
      const bool per_uid_groups = phi || multicut || separated;
      filter_raw_boundary_cuts(raw_cuts,
                               planning_lp,
                               scene_state_cols,
                               num_states,
                               per_uid_groups,
                               filepath);
    }

    // ── α is already registered on every phase (including the
    //    last) by `SDDPMethod::initialize_alpha_variables`, pinned
    //    at `lowb = uppb = 0`.  Each successful boundary-cut
    //    install below calls `bound_alpha(…, last_phase)` to
    //    release that pin — same contract as the backward-pass
    //    cut sites.  No separate add-α pass is needed here.

    // ── Add cuts to the LP ──────────────────────────────────────
    // Pre-fix this scope captured `sa = effective_scale_alpha(...)`
    // and `scale_obj = bdr_li.scale_objective()` to pre-divide and
    // pre-multiply the cut row's RHS / coefficients.  Both factors
    // are now applied by `LinearInterface::compose_physical` itself
    // (step 1: × col_scale, step 1b: ÷ scale_objective), so the
    // assembly below emits pure physical-space rows and the locals
    // are no longer needed.

    // When FutureCost.valuation == present_value, apply the
    // effective discount factor of the last phase's last stage to
    // the cut RHS and coefficients.  This brings present-value cuts
    // into the same basis as the LP objective.
    const auto valuation = options.boundary_cuts_valuation;
    double bc_discount = 1.0;
    if (valuation == BoundaryCutsValuation::present_value) {
      const auto& last_phase_lp = sim.phases()[last_phase];
      if (!last_phase_lp.stages().empty()) {
        bc_discount = last_phase_lp.stages().back().discount_factor();
        SPDLOG_INFO(
            "Boundary cuts: applying present-value discount factor {:.6f}",
            bc_discount);
      }
    }

    // Terminal α layout of a scene: `n_source` columns per scenario (1, or
    // one per source scene / plane hydrology), scenario by scenario.  The
    // probability of a scenario rides on the cut, or on the α price
    // (`alpha_col_weights`): never on both.
    struct AlphaLayout
    {
      std::size_t n_source {0};
      bool priced_by_probability {false};
      std::vector<double> shares;
    };
    StrongIndexVector<SceneIndex, AlphaLayout> alpha_layout(
        static_cast<std::size_t>(num_scenes));
    for (auto&& [si, layout] : enumerate<SceneIndex>(alpha_layout)) {
      layout.n_source = alpha_cols_on_cell(sim, si, last_phase).size()
          / scene_state_cols[si].size();
      layout.priced_by_probability = terminal_alpha_priced_by_probability(
          layout.n_source, phi ? layout.n_source : 0);
      layout.shares = scenario_shares(sim.scenes()[si]);
    }

    IterationIndex max_iteration {};
    int cuts_loaded = 0;
    // separated: cuts of a scene uid this run does not have, dropped.
    int separated_cuts_dropped = 0;
    // multicut-only: PLP cuts whose source scenario UID is not in the gtopt
    // scene set (e.g. when --hydrologies selects N_gtopt < NVarPhi) have no
    // varphi_s column to land on and are dropped.  Dropping them silently
    // biases the terminal value function (the dropped scenarios' cost-to-go
    // is ignored), so we count and warn — see the lp-numerics analysis that
    // keeps `combined` (mechanism A) the plp2gtopt default.
    int multicut_cuts_dropped = 0;
    // Per-scene accumulator: collect every (scene_index → SparseRow) install
    // here, then dispatch one bulk `add_rows` per scene at the end of the
    // outer loop.  Saves ~`raw_cuts.size()` backend round-trips per scene
    // on the boundary-cut load path (which can be thousands of cuts in a
    // production recovery run).  Row construction below is unchanged —
    // only the install step moves from per-cut `add_cut_row` to the
    // collect-then-bulk pattern below.
    StrongIndexVector<SceneIndex, std::vector<SparseRow>> scene_cuts(
        static_cast<size_t>(num_scenes));
    // Feasibility rows per scene (no α; installed as CutType::Feasibility,
    // never mean-shifted, never part of the single-cut equality).
    StrongIndexVector<SceneIndex, std::vector<SparseRow>> scene_fcuts(
        static_cast<size_t>(num_scenes));
    int fcuts_loaded = 0;
    // Row number of cut @p n on scenario @p k of @p n_scenarios (unique in
    // the scene; `n` itself with one scenario).
    const auto row_offset = [](int n, std::size_t n_scenarios, std::size_t k)
    { return (n * static_cast<int>(n_scenarios)) + static_cast<int>(k); };
    for (const auto& rc : raw_cuts) {
      // ── Feasibility row: `Σ −coeffᵣ·xᵣ ≥ rhs` on the last phase's
      //    state columns, no α.  `separated`: the cut's own scene; every
      //    other mode: every scene (the future must be feasible for each
      //    scenario the shared / φ expectation averages).
      if (rc.feasibility) {
        SceneIndex f_start {0};
        SceneIndex f_end {num_scenes};
        if (separated) {
          const auto it = scene_uid_to_index.find(rc.scene_uid);
          if (it == scene_uid_to_index.end()) {
            continue;
          }
          f_start = it->second;
          f_end = next(it->second);
        }
        for (const auto scene_index : iota_range(f_start, f_end)) {
          // One row per scenario: each must end in a feasible state.
          const auto& scenario_cols = scene_state_cols[scene_index];
          for (std::size_t k = 0; k < scenario_cols.size(); ++k) {
            auto row = SparseRow {
                .lowb = rc.rhs,
                .uppb = LinearProblem::DblMax,
                .variable_uid = sim.uid_of(last_phase),
                .context = make_iteration_context(
                    sim.uid_of(scene_index),
                    sim.uid_of(last_phase),
                    uid_of(rc.iteration_index),
                    row_offset(
                        cuts_loaded + fcuts_loaded, scenario_cols.size(), k)),
            };
            sddp_boundary_fcut_tag.apply_to(row);
            const auto ncoeffs = std::min(num_states, rc.coeffs.size());
            for (std::size_t ci = 0; ci < ncoeffs; ++ci) {
              if (const auto& col_opt = scenario_cols[k][ci];
                  col_opt.has_value() && rc.coeffs[ci] != 0.0)
              {
                row[*col_opt] = -rc.coeffs[ci];
              }
            }
            if (!row.cmap.empty()) {
              scene_fcuts[scene_index].push_back(std::move(row));
            }
          }
        }
        max_iteration = std::max(max_iteration, rc.iteration_index);
        ++fcuts_loaded;
        continue;
      }

      // Determine which scenes get this cut, and which α column it targets.
      //   * separated (per_scene): install only on the matching scene's α.
      //   * combined  (shared):    broadcast onto every scene's single α.
      //   * multicut:               broadcast onto EVERY scene's terminal LP
      //     but target `varphi_{source}` (the α dedicated to the cut's source
      //     scenario), never the destination's own α — keeping each
      //     scenario's terminal cuts on a dedicated column.
      //   * phi_expectation:        broadcast onto EVERY scene's terminal LP,
      //     targeting `varphi_{rank(plane)}` — the φ column dedicated to the
      //     cut's PLANE HYDROLOGY (the CSV `scene` value is PLP's ISimul,
      //     not a gtopt scene uid), at full magnitude.
      SceneIndex scene_start {0};
      SceneIndex scene_end {num_scenes};
      std::optional<SceneIndex> source_scene;
      if (phi) {
        const auto it = plane_rank.find(rc.scene_uid);
        if (it == plane_rank.end()) {
          // Unreachable by construction (the map covers every raw cut's
          // plane uid) — defensive skip rather than a misrouted column.
          SPDLOG_WARN(
              "Boundary cut (iter={}, plane={}) missing from the "
              "plane-rank map -- skipping",
              uid_of(rc.iteration_index),
              rc.scene_uid);
          continue;
        }
        source_scene = SceneIndex {static_cast<Index>(it->second)};
      } else if (separated || multicut) {
        const auto it = scene_uid_to_index.find(rc.scene_uid);
        if (it == scene_uid_to_index.end()) {
          // Spdlog formats the structured cut-identity tuple
          // directly — no pre-baked name string.
          SPDLOG_TRACE(
              "Boundary cut (iter={}, scene_uid={}) not found in "
              "scene_array -- skipping",
              uid_of(rc.iteration_index),
              rc.scene_uid);
          if (multicut) {
            ++multicut_cuts_dropped;
          } else {
            ++separated_cuts_dropped;
          }
          continue;
        }
        if (multicut) {
          // Broadcast to all scenes; target this scenario's own varphi_s.
          source_scene = it->second;
        } else {
          scene_start = it->second;
          scene_end = next(it->second);
        }
      }

      for (const auto scene_index : iota_range(scene_start, scene_end)) {
        const auto& scenario_cols = scene_state_cols[scene_index];
        const auto& layout = alpha_layout[scene_index];
        for (std::size_t k = 0; k < scenario_cols.size(); ++k) {
          const auto source =
              source_scene ? to_size(*source_scene) : std::size_t {0};
          if (source >= layout.n_source) {
            continue;  // No α on this (scene, phase) — nothing to add
          }
          const auto* alpha_svar = find_alpha_state_var(
              planning_lp.simulation(),
              scene_index,
              last_phase,
              SceneIndex {static_cast<Index>((k * layout.n_source) + source)});
          if (alpha_svar == nullptr) {
            continue;
          }

          // IterationContext carries a per-cut (iter, offset) pair
          // so multiple boundary cuts for the same (scene, phase)
          // don't collide on the metadata-based duplicate detector
          // in `LinearInterface::add_row`.  The iteration is read
          // from the optional ``iteration`` CSV column
          // (``rc.iteration_index``);
          // ``cuts_loaded`` breaks ties when the same iteration emits
          // multiple cuts.
          // Build the row in PURE PHYSICAL units.  `add_cut_row`
          // forwards through `LinearInterface::compose_physical`
          // (`linear_interface.cpp:1118-1200`) which applies the
          // `× col_scale` and `÷ scale_objective` exactly once.  The
          // earlier form pre-divided by `scale_obj` and pre-multiplied
          // by `col_scale` here, so `compose_physical` ended up applying
          // both factors a second time → `get_row_low()` returned
          // `phys_rhs / scale_obj` instead of `phys_rhs`, breaking the
          // documented round-trip invariant
          // (`compose_physical` block comment, lines 1142-1146) and
          // making boundary cuts effectively non-binding under
          // `scale_obj != 1`.  Captured by
          // `test_sddp_boundary_cuts_round_trip.cpp` (audit P0-1).
          //
          // `row.scale = 1.0` (the `SparseRow` default) leaves
          // `composite_scale` to be filled by `compose_physical`'s
          // step 1b alone, matching the canonical SDDP optimality cut
          // built by `build_benders_cut_physical` overload 1
          // (`benders_cut.cpp:100-134`) — same row shape, same dual
          // semantics.
          // Cut files hold optimality cuts at UNIT probability; the scene
          // LP weighs its costs by its probability, so the cut it gets is
          // `α ≥ p (rhs + g·x)` with p the probability, in THIS run, of
          // the scene whose future the cut bounds: the destination scene
          // (separated / combined) or the source scenario of the
          // `varphi_S` column (multicut).  `phi_expectation` installs the
          // PLP planes at full magnitude (the φ columns carry the weight).
          // A scene with several scenarios gets the row once per scenario, on
          // that scenario's α and end state, with the SCENARIO's probability:
          // on the cut here, or on the α price (phi_expectation and multicut
          // over several scenes).
          const double scene_weight = phi
              ? 1.0
              : sim.scenes()[source_scene.value_or(scene_index)]
                    .probability_factor();
          const double weight = layout.priced_by_probability
              ? scene_weight
              : scene_weight * layout.shares[k];
          const double cut_factor = bc_discount * weight;
          auto row = SparseRow {
              .lowb = rc.rhs * cut_factor,
              .uppb = LinearProblem::DblMax,
              .variable_uid = sim.uid_of(last_phase),
              // ``rc.iteration_index`` is populated by the CSV parser
              // above directly from the ``iteration`` column.
              .context = make_iteration_context(
                  sim.uid_of(scene_index),
                  sim.uid_of(last_phase),
                  uid_of(rc.iteration_index),
                  row_offset(cuts_loaded, scenario_cols.size(), k)),
          };
          // CutTag refactor (origin/cleanup/sddp-cut-tag-magic-strings)
          // — bundles `class_name = "Boundary"` + `constraint_name = "cut"`
          // into a single fluent `apply_to(row)` call, so the row's
          // metadata stays in lock-step if either name is later renamed.
          sddp_boundary_cut_tag.apply_to(row);
          // α physical coefficient = 1.0 (canonical optimality form
          // ``α ≥ Σᵢ rcᵢ · xᵢ + b``).  ``compose_physical`` step 1
          // multiplies by ``col_scales[α] = scale_alpha`` and step 1b
          // divides by ``scale_obj``; the resulting LP-space coefficient
          // matches the `build_benders_cut_physical` reference path.
          // (Row's default `.scale = 1.0` keeps the row in pure physical
          // units — `compose_physical` applies col_scale + ÷scale_obj
          // exactly once.  See P0-1 fix in commit eb7bc1f0.)
          row[alpha_svar->col()] = 1.0;

          const auto ncoeffs = std::min(num_states, rc.coeffs.size());
          for (std::size_t ci = 0; ci < ncoeffs; ++ci) {
            const auto& col_opt = scenario_cols[k][ci];
            if (!col_opt.has_value()) {
              continue;  // skip_coeff: drop missing coefficient
            }
            const auto coeff = rc.coeffs[ci];
            if (coeff != 0.0) {
              // State-variable physical coefficient in $/(physical-unit).
              // `compose_physical` applies the column scale itself.
              row[*col_opt] = -coeff * cut_factor;
            }
          }

          // Boundary cuts encode the future-cost function at the
          // horizon (optimality-style: α ≥ state-dependent RHS on the
          // last phase).  Each row always carries α (set above via
          // `row[alpha_svar->col()] = 1.0`), so the Optimality gate in
          // `bound_alpha_for_cut` releases the bootstrap pin during the
          // batched install pass below.  Pass `cut_coeff_eps` so loaded
          // cuts share the same numerical-noise filter that the SDDP
          // backward-pass uses for generated cuts (audit P2-1) — without
          // it, the install path defaulted to ``eps=0`` and small
          // physical coefficients (e.g., ill-conditioned PLP exports)
          // could survive into the LP and degrade kappa.
          scene_cuts[scene_index].push_back(std::move(row));
        }
      }
      max_iteration = std::max(max_iteration, rc.iteration_index);
      ++cuts_loaded;
    }

    // ── α-rebase (mean-shift): zero-mean cut RHSs via obj_constant ──
    //
    // Opt-in via `options.boundary_cuts_mean_shift` (default off).
    // Disabled-path leaves `scene_c_bar` all-zero, so the CALLER's
    // `add_obj_constant` restitution is skipped entirely — the
    // pre-existing cut RHS magnitudes survive byte-identical and
    // every test that asserts on raw on-disk RHS continues to pass.
    //
    // Enabled-path is an algebraically equivalent rewrite that
    // lets the LP-side α variable be centred around 0 instead of
    // carrying the boundary cuts' typical multi-million-dollar
    // terminal-value baseline.  Definition: α' = α − c̄ where c̄ is
    // the per-scene mean of installed cut RHSs (post-`bc_discount`,
    // same units as `row.lowb`).
    //
    // For each scene with at least one cut, this loader:
    //   1. computes c̄_scene = mean(cut.lowb over cuts on this scene),
    //   2. subtracts c̄_scene from every cut.lowb on the scene,
    //   3. returns c̄_scene in `alpha_offsets_per_scene`.
    // The CALLER then restores the algebraically-original objective by
    // handing c̄ to the solver's NATIVE objective offset via
    // `LinearInterface::add_obj_constant`: `MonolithicMethod` folds it into
    // the single scene LP (last phase = whole LP), and `SDDPMethod` folds it
    // into each scene's FIRST-phase master LP (see those files for why the
    // first phase is the correct fold site under the SDDP decomposition).
    //
    // Effects / properties (enabled):
    //   * Cut RHS range is unchanged (mean shift, not rescale), but
    //     values centre on zero — LP equilibration sees comparable
    //     RHS magnitudes for boundary vs. runtime cuts.
    //   * Subsequent backward-pass cuts compose naturally — they're
    //     computed from the shifted LP, so their intercepts already
    //     live in the same basis.
    //   * The α pin (`lowb = uppb = 0` from
    //     `register_alpha_variables`) does NOT need to change: the
    //     first cut install releases α to `(−∞, +∞)`, where α can
    //     be negative.
    //   * c̄ = 0 (no cuts on a scene, or already zero-mean) is a
    //     no-op shift — the caller's `add_obj_constant(0)` is harmless.
    //   * Loaded cut files round-trip correctly: c̄ is recomputed
    //     from the on-disk RHSs each time, and the recomputed value
    //     matches the original because the load is deterministic.
    // `phi_expectation` KEEPS the mean shift for NUMERICAL STABILITY: the
    // raw per-hydrology intercepts (PLP `LDPhiPrv`) are O(1e9), so an
    // un-centred α' leaves every terminal φ_j column O(1e9) even after
    // `scale_alpha` equilibration — a poorly-conditioned variation band
    // riding on a huge baseline.  The shift centres each φ_j near zero,
    // exactly as in the single-α path.  The ONLY phi-specific difference
    // is the RESTITUTION factor (`terminal_shift_weight`):
    // with the N φ_j columns each priced `p_s/NVarPhi`, shifting every
    // cut by c̄ drops the future term by `Σ_j (p_s/NVarPhi)·c̄ = p_s·c̄`,
    // NOT the full c̄.  Multicut over several scenes is the same with
    // price p_s and one shift per source scene that has cuts:
    // `p_s·M·c̄`.  The callers fold back `alpha_restitution_per_scene`
    // — this closes Lemma B1 (§9) for the
    // multi-column layout (the §9 "M4 caveat": restitution =
    // (Σ col weights)·c̄; here Σ = p_s).  The physical c̄ stored in
    // `scene_c_bar` remains the SHIFT magnitude (unscaled), so
    // `scene_alpha_offset()` keeps exposing the raw c̄ for output/tests;
    // the price is applied solely in `alpha_restitution_per_scene`.
    const bool mean_shift = options.boundary_cuts_mean_shift;
    StrongIndexVector<SceneIndex, double> scene_c_bar(num_scenes, 0.0);
    StrongIndexVector<SceneIndex, double> scene_restitution(num_scenes, 0.0);
    if (mean_shift) {
      // ── State-var column → final-target value (efin / eini) ─────────
      // The α-rebase offset `c` is the cut value at the *expected
      // satisfied* end-state, which mirrors the Python oracle
      // (`build_fcf_alpha_terms`: `c = FCF − Σ wv·efin`).  Evaluating the
      // cut at the reservoir's `efin` end-of-horizon target — rather than
      // the bound-box midpoint — gives the least objective perturbation
      // when the efin target is met, and keeps the LP-side α' centred on
      // ~0 at the solution.  Fall back to `eini`, then the LP-bound
      // midpoint (= (emin+emax)/2 in physical units), when `efin` is
      // absent.  NOTE: we only *read* the existing `efin`; we never set
      // `efin = eini`.
      //
      // The map keys the last-phase state-var LP column to its target so
      // the per-cut loop can prefer it over the midpoint per coefficient.
      const auto scene_targets = [&](SceneIndex si)
      {
        std::unordered_map<ColIndex, double> col_target;
        const auto n_scenarios = scene_state_cols[si].size();
        map_reserve(col_target,
                    (sys.reservoir_array.size() + sys.battery_array.size())
                        * n_scenarios);
        const auto add_target = [&](std::string_view cname,
                                    Uid elem_uid,
                                    std::optional<double> target)
        {
          if (!target.has_value()) {
            return;
          }
          // Same phase-state columns the cut rows were resolved to (the
          // last stage's efin of the last phase, per scenario).
          for (std::size_t k = 0; k < n_scenarios; ++k) {
            if (const auto col = bc_state_col(sim, si, k, cname, elem_uid)) {
              col_target[*col] = *target;
            }
          }
        };
        for (const auto& rsv : sys.reservoir_array) {
          // efin first, then eini; never assign efin = eini (read-only).
          const auto target = rsv.efin.has_value() ? rsv.efin : rsv.eini;
          add_target("Reservoir", rsv.uid, target);
        }
        for (const auto& bat : sys.battery_array) {
          // Batteries have no end-of-horizon target field; eini is the
          // closest analogue (initial state of charge).  Midpoint fallback
          // otherwise.
          add_target("Battery", bat.uid, bat.eini);
        }
        return col_target;
      };

      // c̄_scene is the mean of each cut's value AT THE MIDPOINT
      // STATE — i.e., `rhs + ⟨g, midpoint⟩` where `midpoint_i =
      // ½ (lowb_i + uppb_i)` for each state variable `i`.  Equivalent
      // to the "expected α value" if every state variable were
      // uniformly distributed on its physical bound box.  Subtracting
      // this from each cut's `lowb` centres the LP-side α' at
      // (approximately) zero across the polyhedral region the
      // backward pass is likely to visit, which is sharper than the
      // simple `mean(rhs)` for cuts with non-zero state coefficients.
      //
      // Cut row sign convention: rows are `α + Σ (−gᵢ) sᵢ ≥ rhs`, so
      // `cut.cmap[sᵢ] = −gᵢ`.  The cut's value at the midpoint is
      // `rhs + Σ gᵢ × midᵢ = rhs − Σ cut.cmap[sᵢ] × midᵢ` — the
      // subtraction below absorbs the `−1` factor.
      //
      // Unbounded state variables: when any non-α coefficient touches
      // a state with an unbounded raw bound (±infinity), the midpoint
      // is undefined and the cut is skipped from the average — same
      // safety gate as `apply_alpha_floor` in
      // `source/sddp_method_alpha.cpp`.  Cuts that survive the gate
      // are still installed; only their contribution to c̄ is dropped.
      for (auto&& [si, cuts] : enumerate<SceneIndex>(scene_cuts)) {
        if (cuts.empty()) {
          continue;
        }
        const auto* alpha_svar = find_alpha_state_var(sim, si, last_phase);
        if (alpha_svar == nullptr) {
          continue;  // no α on this (scene, phase) → no shift
        }
        const auto alpha_cols = alpha_cols_on_cell(sim, si, last_phase);
        const auto is_alpha = [&](ColIndex col)
        {
          return std::ranges::contains(
              alpha_cols, col, &std::pair<ColIndex, Uid>::first);
        };
        const auto col_target = scene_targets(si);
        const auto& li = planning_lp.system(si, last_phase).linear_interface();
        const auto col_low_phys = li.get_col_low();
        const auto col_upp_phys = li.get_col_upp();
        const auto col_low_raw = li.get_col_low_raw();
        const auto col_upp_raw = li.get_col_upp_raw();

        double sum_at_mid = 0.0;
        int n_finite = 0;
        for (const auto& cut : cuts) {
          double cut_at_mid = cut.lowb;
          bool unbounded = false;
          for (const auto& [col, coef] : cut.cmap) {
            if (is_alpha(col)) {
              continue;
            }
            if (coef == 0.0) {
              continue;
            }
            const auto idx = static_cast<std::size_t>(col);
            if (li.is_pos_inf(col_upp_raw[idx])
                || li.is_neg_inf(col_low_raw[idx]))
            {
              unbounded = true;
              break;
            }
            // Prefer the reservoir/battery final-target value (efin /
            // eini) when available — the cut value there is `c`, the
            // cost-to-go at the expected satisfied end-state (mirrors the
            // Python oracle `c = FCF − Σ wv·efin`).  Fall back to the
            // bound-box midpoint when no target is registered for this
            // column.
            const auto target_it = col_target.find(col);
            const double eval_point = (target_it != col_target.end())
                ? target_it->second
                : 0.5 * (col_low_phys[col] + col_upp_phys[col]);
            // cmap holds −gᵢ; the cut value at `eval_point` is
            //   `rhs + ⟨g, eval⟩ = rhs − Σ cmap[sᵢ] × evalᵢ`.
            cut_at_mid -= coef * eval_point;
          }
          if (unbounded) {
            continue;
          }
          sum_at_mid += cut_at_mid;
          ++n_finite;
        }
        if (n_finite > 0) {
          // Several scenarios with the probability on the cuts: the scene
          // has one cost-1 α per scenario, so its offset is the SUM of the
          // scenario offsets.  It is split by scenario probability below;
          // any split is exact, this one centres every α.
          const auto& layout = alpha_layout[si];
          const auto n_scenarios = scene_state_cols[si].size();
          const bool split = n_scenarios > 1 && !layout.priced_by_probability;
          const double mean = sum_at_mid / static_cast<double>(n_finite);
          const double c_bar =
              split ? mean * static_cast<double>(n_scenarios) : mean;
          // α' = α − c̄ is a clean change of variable.  α is
          // registered (`sddp_method_alpha.cpp:107`) with
          // `cost = 1.0` (physical $), so the obj_value drop from
          // the substitution is exactly `−c̄` per scene — no
          // `cost_factor` (= prob × disc × dur) multiplier.  The raw
          // `c̄` is returned to the caller (`SDDPMethod`), which
          // restores the algebraically-original objective by folding
          // it into the first-phase master LP's NATIVE objective
          // offset via `add_obj_constant` — so `get_obj_value()` (and
          // thus every UB/LB site) already carries it; no display
          // add-back remains.
          //
          // History: commit `ccd2833c` (2026-05-16) pre-multiplied
          // by `cf` claiming "α's coefficient is `cf`, not 1.0".
          // That misread the α column registration — α's obj
          // coefficient really is 1.0 (per-period costs are baked
          // into other cols' coefficients via `block_ecost`, not
          // into α's).  Reverted 2026-05-17 to the initial
          // (`f9181432`) form.
          scene_c_bar[si] = c_bar;
          // Only the α columns with cuts are shifted: a multicut source
          // without cuts keeps its α at 0 and takes nothing back.
          const auto n_shifted = static_cast<std::size_t>(std::ranges::count_if(
              alpha_cols,
              [&](const auto& alpha)
              {
                return std::ranges::any_of(
                    cuts,
                    [&](const SparseRow& cut)
                    { return cut.cmap.contains(alpha.first); });
              }));
          scene_restitution[si] = c_bar
              * terminal_shift_weight(sim,
                                      si,
                                      layout.n_source,
                                      n_shifted / n_scenarios,
                                      phi ? layout.n_source : 0);
          if (c_bar != 0.0) {
            for (auto& cut : cuts) {
              if (!split) {
                cut.lowb -= c_bar;
                continue;
              }
              for (auto&& [pos, alpha] : enumerate(alpha_cols)) {
                if (cut.cmap.contains(alpha.first)) {
                  cut.lowb -= c_bar
                      * layout.shares[static_cast<std::size_t>(pos)
                                      / layout.n_source];
                  break;
                }
              }
            }
          }
        }
      }
    }

    // Per-scene install through the unified `gtopt::add_cut_row` entry
    // (sddp_types.hpp) — same path that runtime-generated optimality
    // cuts take in `SDDPMethod::backward_pass_single_phase`.  That
    // single call handles, per cut, in this order:
    //
    //   1. α-release via `bound_alpha_for_cut` when the cut references
    //      α (boundary cuts always do — `row[alpha_svar->col()] = 1.0`
    //      is set in the build loop above).  Idempotent across the
    //      batch, so a redundant release across N cuts is a cheap
    //      `set_col_low_raw / set_col_upp_raw` no-op.
    //   2. `LinearInterface::add_cut_row` which `add_row`s the cut
    //      AND `record_cut_row`s it.  Post the `6cf57176` fix this
    //      tracks under every `LowMemoryMode` (including `off`), so
    //      every `clone_from_flat(with_replay=true)` produced AFTER
    //      `freeze_for_cuts` will see the boundary cuts re-applied
    //      from `m_replay_.active_cuts()` — load_flat alone would
    //      load only the pre-snapshot structural rows.
    //
    // Using the unified path here (rather than the previous bulk
    // add_rows + manual record_cut_row split) keeps the boundary-cut
    // install semantically identical to the runtime cut install, so a
    // future change to `add_cut_row` propagates here automatically and
    // there is one canonical sequence of "release → add → record" that
    // every cut on α follows.  The N≈1k per-cut calls at startup are
    // dwarfed by even one SDDP iteration's solve time.
    //
    // FutureCost.single_cut_equality (default true): when a scene has
    // exactly ONE boundary cut, install it as the EQUALITY ``α + Σ
    // wvᵣ·efinᵣ = FCF`` with α freed (the continuous PLEXOS-style terminal
    // value).  When the active FutureCost element sets it ``false`` the lone
    // cut stays the slack-able ``≥`` Benders lower-bound form (α NOT freed)
    // — used for a faithful comparison against a user-authored ``≥`` cut.
    // No FutureCost element / unset ⇒ ``value_or(true)`` ⇒ legacy behaviour.
    const auto* fc = gtopt::active_future_cost(planning_lp);
    const bool single_cut_equality_opt = (fc == nullptr)
        || fc->single_cut_equality.value_or(
            DefaultRef<Bool> {"future-cost", "single-cut-equality"});

    for (auto&& [si, cuts] : enumerate<SceneIndex>(scene_cuts)) {
      if (cuts.empty()) {
        continue;
      }
      // Single linear terminal value (the typical PLP / PLEXOS boundary
      // cut, one row per scene): install it as an EQUALITY and free α, so
      // the cut becomes the *continuous* terminal value (PLEXOS-style
      // ``+ Σ wvᵣ·efinᵣ``) rather than a slack-able ``≥`` lower bound that
      // is ignored above the efin target.  With ``α + Σ wvᵣ·efinᵣ = FCF``
      // and α free, α is pinned to ``FCF − Σ wvᵣ·efinᵣ``, so its dual is 1
      // and every reservoir's terminal storage is priced at ``wvᵣ`` on
      // both sides of the target — matching how PLEXOS applies its single
      // MT water value.  With MANY cuts (a piecewise-linear future cost)
      // we keep the ``≥`` Benders form (the value function is the max of
      // its supporting cuts) regardless of single_cut_equality.
      // `phi_expectation` never converts: each φ_j is defined as the MAX
      // over its plane's cuts (PLP leaves φ free with ``≥`` rows;
      // `leeplaem.f`), so even a degenerate one-cut file keeps the
      // Benders form.
      // With several scenarios the scene holds one copy of the cut per
      // scenario, each on its own α.
      const bool as_equality = (cuts.size() == scene_state_cols[si].size())
          && single_cut_equality_opt && !phi;
      if (as_equality) {
        for (auto& cut : cuts) {
          cut.uppb = cut.lowb;  // ``≥``  →  ``=``
        }
      }
      // Batch install: same rows in the same order as one `add_cut_row`
      // per cut, with a single α re-floor for the scene instead of one
      // full rescan of `active_cuts()` per cut (quadratic in the number
      // of boundary cuts; `GTOPT_ALPHA_FLOOR_PER_CUT=1` restores it).
      std::ignore = gtopt::add_cut_rows(planning_lp,
                                        si,
                                        last_phase,
                                        CutType::Optimality,
                                        cuts,
                                        options.cut_coeff_eps);
      if (as_equality) {
        // Free α (override the cut-derived floor `bound_alpha_for_cut`
        // installs) so the equality is feasible when Σ wvᵣ·efinᵣ > FCF —
        // α must be able to go negative for the reward to keep applying as
        // the reservoir conserves above the target.
        auto& li = planning_lp.system(si, last_phase).linear_interface();
        for (const auto& [col, uid] : alpha_cols_on_cell(sim, si, last_phase)) {
          if (std::ranges::any_of(cuts,
                                  [&](const SparseRow& cut)
                                  { return cut.cmap.contains(col); }))
          {
            li.set_col_low_raw(col, -li.infinity());
          }
        }
      }
      // Log the per-scene mean-shift (the shift itself was applied
      // to `cut.lowb` in the pre-install pass above).  The c̄
      // offsets are returned in `CutLoadResult`; `SDDPMethod` folds
      // them into the first-phase master LP's native objective offset
      // via `add_obj_constant`, so the reported UB / LB carry the
      // pre-shift physical objective without any display add-back.
      const double c_bar = scene_c_bar[si];
      if (c_bar != 0.0) {
        SPDLOG_INFO(
            "SDDP boundary cuts: α-rebase scene_uid={} c̄={:.6e} "
            "({} cuts shifted)",
            sim.uid_of(si),
            c_bar,
            cuts.size());
      }
      // Terminal α stays free (no derived floor).  An earlier version
      // pinned α_T's column at a cut-derived lower-bound floor to
      // close a `CPX_STAT_UNBOUNDED` window on aperture clones with
      // perturbed trial states; under mean-shift the floor was
      // conflated with α's natural movement, so we drop the pin
      // entirely.  α_T behaves like any other α_t — bounded only by
      // its cuts.  Re-add the floor here if `CPX_STAT_UNBOUNDED`
      // resurfaces at the terminal phase under aperture perturbations.
    }

    // Feasibility rows: plain state constraints (no α to release).
    for (auto&& [si, fcuts] : enumerate<SceneIndex>(scene_fcuts)) {
      if (!fcuts.empty()) {
        std::ignore = gtopt::add_cut_rows(planning_lp,
                                          si,
                                          last_phase,
                                          CutType::Feasibility,
                                          fcuts,
                                          options.cut_coeff_eps);
      }
    }
    if (fcuts_loaded > 0) {
      SPDLOG_INFO(
          "SDDP: loaded {} boundary feasibility cut(s) from {} (state "
          "constraints, no α)",
          fcuts_loaded,
          filepath);
    }

    if (cuts_skipped > 0) {
      SPDLOG_WARN(
          "Boundary cuts: skipped {} cut(s) referencing "
          "missing state variables",
          cuts_skipped);
    }

    // One LP scene for several hydrologies and a file with one scene per
    // hydrology: the usual mistake, so say it (with one scenario per scene
    // a file with more scenes than the run is normal).
    if (separated_cuts_dropped > 0
        && std::ranges::any_of(
            scene_state_cols, [](const auto& cols) { return cols.size() > 1; }))
    {
      SPDLOG_WARN(
          "Boundary cuts {}: mode=separated dropped {} cut(s) whose scene is "
          "not a scene of this run.  A scene here holds several scenarios; "
          "the file's `scene` is matched with the scene uid, never with the "
          "scenario uid.  Use mode=combined, average or phi_expectation to "
          "apply every cut to every scenario",
          filepath,
          separated_cuts_dropped);
    }

    if (multicut_cuts_dropped > 0) {
      SPDLOG_WARN(
          "SDDP multicut boundary: dropped {} cut(s) whose source scenario "
          "UID is not in the gtopt scene_array (N_scenes < NVarPhi).  The "
          "terminal value function ignores those scenarios' cost-to-go, "
          "biasing LB downward.  Prefer boundary_cuts_mode=combined "
          "(per_scene α) when the scene set is a subset of the PLP "
          "hydrologies.",
          multicut_cuts_dropped);
    }

    SPDLOG_INFO(
        "SDDP: loaded {} boundary cuts from {} (mode={}, "
        "max_iters={})",
        cuts_loaded,
        filepath,
        enum_name(mode),
        max_iters);
    // The flatten-time "LP coefficient analysis" never sees cut rows:
    // report the LP-raw range with the cuts and what the cut filter did.
    log_cut_coefficient_stats(planning_lp, "boundary cuts");
    return CutLoadResult {
        .count = cuts_loaded + fcuts_loaded,
        .max_iteration = max_iteration,
        // Return the per-scene α-rebase offsets (zero-filled when the
        // shift is disabled).  SDDPMethod folds these into the first-phase
        // master LP's native objective offset (`add_obj_constant`) so the
        // user sees physical (pre-shift) UB / LB values regardless of how
        // the cuts are stored internally on the LP.
        .alpha_offsets_per_scene = std::move(scene_c_bar),
        .alpha_restitution_per_scene = std::move(scene_restitution),
    };

  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format(
            "Error loading boundary cuts from {}: {}", filepath, e.what()),
    });
  }
}

}  // namespace gtopt
