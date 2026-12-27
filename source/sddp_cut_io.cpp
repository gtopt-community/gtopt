/**
 * @file      sddp_cut_io.cpp
 * @brief     Cut persistence (save/load) for SDDP solver
 * @date      2026-03-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the cut save/load free functions declared in sddp_cut_io.hpp.
 * Extracted from sddp_solver.cpp to reduce file size and improve
 * modularity.  All functions take explicit parameters rather than
 * accessing class members.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#  include <arrow/compute/api.h>
#endif
#if GTOPT_USE_ARROW
#  include <arrow/csv/api.h>
#endif
#if GTOPT_USE_ARROW
#  include <arrow/io/api.h>
#endif
#include <gtopt/csv_reader.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/fmap.hpp>
#if GTOPT_USE_ARROW
#  include <gtopt/path_sandbox_arrow.hpp>
#endif
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

// ─── UID lookup helpers ─────────────────────────────────────────────────────

[[nodiscard]] auto build_phase_uid_map(const PlanningLP& planning_lp)
    -> flat_map<PhaseUid, PhaseIndex>
{
  const auto& phases = planning_lp.simulation().phases();
  flat_map<PhaseUid, PhaseIndex> phase_map;
  map_reserve(phase_map, phases.size());
  for (auto&& [pi, phase] : enumerate<PhaseIndex>(phases)) {
    phase_map.emplace(phase.uid(), pi);
  }
  return phase_map;
}

auto find_per_scenario_state_scene(const SimulationLP& sim)
    -> std::optional<SceneIndex>
{
  const auto last_phase = sim.last_phase_index();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    if (sim.scenes()[si].scenarios().size() <= 1) {
      continue;
    }
    for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
      if (pi == last_phase) {
        continue;  // hands its state to no later phase
      }
      // (class, uid, column, stage) seen under another scenario.
      std::map<std::tuple<std::string_view, Uid, std::string_view, StageUid>,
               ScenarioUid>
          owner;
      for (const auto& [key, svar] : sim.state_variables(si, pi)) {
        const auto [it, inserted] =
            owner.try_emplace(std::tuple {key.class_name.full_name(),
                                          key.uid,
                                          key.col_name,
                                          key.stage_uid},
                              key.scenario_uid);
        if (!inserted && it->second != key.scenario_uid) {
          return si;
        }
      }
    }
  }
  return std::nullopt;
}

auto multi_scenario_cut_save_error(const SimulationLP& sim,
                                   std::string_view target)
    -> std::optional<Error>
{
  const auto scene = find_per_scenario_state_scene(sim);
  if (!scene.has_value()) {
    return std::nullopt;
  }
  return Error {
      .code = ErrorCode::InvalidInput,
      .message = std::format(
          "SDDP cuts not written to '{}': scene {} holds {} scenarios, each "
          "with its own state columns, but a cut file "
          "identifies each state coefficient by (class, variable, uid) "
          "without its scenario; the file would mix the scenarios (use one "
          "scene per scenario)",
          target,
          sim.uid_of(*scene),
          sim.scenes()[*scene].scenarios().size()),
  };
}

[[nodiscard]] auto build_scene_uid_map(const PlanningLP& planning_lp)
    -> flat_map<SceneUid, SceneIndex>
{
  const auto& scenes = planning_lp.simulation().scenes();
  flat_map<SceneUid, SceneIndex> scene_map;
  map_reserve(scene_map, scenes.size());
  for (auto&& [si, scene] : enumerate<SceneIndex>(scenes)) {
    scene_map.emplace(scene.uid(), si);
  }
  return scene_map;
}

// ─── Helper: state-variable name matching ───────────────────────────────────

namespace
{

[[nodiscard]] auto schema_field_name(const SchemaRef& schema, int n)
    -> std::string_view
{
#if GTOPT_USE_ARROW
  return schema.field(n)->name();
#else
  return schema.field(as_column_index(n)).name;
#endif
}

}  // namespace

// ─── Boundary-cut table (CSV or Parquet) ────────────────────────────────────

[[nodiscard]] auto read_boundary_cuts_table(const std::string& filepath,
                                            bool keep_feasibility)
    -> std::expected<ArrowTable, std::string>
{
  // Parquet cut files (certified `gtopt-cuts-parquet/1` or the internal
  // SDDP layout) are read by the Parquet cut reader into the same column
  // layout a CSV gives: `[phase,][iteration,][scene,][type,]rhs,<states>`.
  if (cuts::is_parquet_file(filepath)) {
    auto contents = cuts::read_cut_file(filepath, keep_feasibility);
    if (!contents) {
      return std::unexpected(contents.error());
    }
    return cuts::cut_table_to_arrow(contents->table);
  }

  // CSV: the Arrow CSV reader handles CRLF / whitespace / quoting / type
  // coercion uniformly.  The structured columns are pinned (iteration /
  // scene int32, rhs float64) so a malformed row surfaces here; the
  // state-variable columns vary per case and are inferred (callers cast
  // them to float64).
  // `x.csv` named but `x.csv.zst` / `x.csv.gz` committed reads the
  // compressed file (resolve_csv_file); `.gz` / `.zst` are decompressed.
  auto text = read_csv_file_text(filepath);
  if (!text) {
    return std::unexpected(text.error());
  }
#if GTOPT_USE_ARROW
  const auto read_options = arrow::csv::ReadOptions::Defaults();
  const auto parse_options = arrow::csv::ParseOptions::Defaults();
  auto convert_options = arrow::csv::ConvertOptions::Defaults();
  convert_options.column_types["iteration"] = arrow::int32();
  convert_options.column_types["scene"] = arrow::int32();
  convert_options.column_types["rhs"] = arrow::float64();
  // Optional cut type: text, so `feasibility` and `1` read alike.
  convert_options.column_types["type"] = arrow::utf8();
  // A missing ``iteration`` column (legacy file) is allowed.
  convert_options.include_missing_columns = false;
  auto maybe_reader = arrow::csv::TableReader::Make(
      arrow::io::default_io_context(),
      std::make_shared<arrow::io::BufferReader>(
          arrow::Buffer::FromString(std::move(*text))),
      read_options,
      parse_options,
      convert_options);
  if (!maybe_reader.ok()) {
    return std::unexpected(maybe_reader.status().ToString());
  }
  auto maybe_table = (*maybe_reader)->Read();
  if (!maybe_table.ok()) {
    return std::unexpected(maybe_table.status().ToString());
  }
  return *maybe_table;
#else
  // The native CSV reader (issue #1053): the structured columns are
  // pinned (iteration / scene int32, rhs float64, type text); the
  // state-variable columns are inferred.
  CsvParseOptions parse_options;
  parse_options.newlines_in_values = false;
  const std::vector<CsvColumnTypeOverride> overrides {
      {.name = "iteration", .type = ColumnType::int32},
      {.name = "scene", .type = ColumnType::int32},
      {.name = "rhs", .type = ColumnType::float64},
      {.name = "type", .type = ColumnType::string},
  };
  auto parsed = parse_csv_table(
      std::string_view(*text), parse_options, filepath, overrides);
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  std::vector<Field> fields;
  fields.reserve(parsed->header.size());
  for (std::size_t i = 0; i < parsed->header.size(); ++i) {
    fields.push_back(
        {.name = std::move(parsed->header[i]), .type = parsed->types[i]});
  }
  return make_table(std::move(fields), std::move(parsed->columns));
#endif
}

auto boundary_cut_state_start(const SchemaRef& schema) -> int
{
  // `name` leads the documented boundary-cut CSV (`name,iteration,
  // scene,rhs,<states>`, docs/methods/sddp.md); it is a label, never a
  // state variable.
  static constexpr std::array<std::string_view, 6> meta {
      "name",
      "phase",
      "iteration",
      "scene",
      "type",
      "rhs",
  };
  int n = 0;
  while (std::cmp_less(n, schema.num_fields())
         && std::ranges::find(meta, schema_field_name(schema, n)) != meta.end())
  {
    ++n;
  }
  return n;
}

auto boundary_cut_feasibility_flags(const TableRef& table)
    -> std::expected<std::vector<bool>, std::string>
{
  std::vector<bool> flags(static_cast<std::size_t>(table.num_rows()), false);
  const auto& schema = table.schema();
#if GTOPT_USE_ARROW
  const auto type_idx = schema->GetFieldIndex("type");
  if (type_idx < 0 || type_idx >= boundary_cut_state_start(*schema)) {
    return flags;  // no `type` metadata column: every row is optimality
  }
  auto col = table.column(type_idx);
  if (col->type()->id() != arrow::Type::STRING) {
    arrow::compute::CastOptions cast_opts;
    cast_opts.to_type = arrow::utf8();
    auto cast = arrow::compute::Cast(col, cast_opts);
    if (!cast.ok()) {
      return std::unexpected(
          std::format("cut type column: {}", cast.status().ToString()));
    }
    col = cast->chunked_array();
  }
  std::size_t row = 0;
  for (ChunkIndex ci = 0; ci < col->num_chunks(); ++ci) {
    const auto arr =
        std::dynamic_pointer_cast<arrow::StringArray>(col->chunk(ci));
    if (!arr) {
      return std::unexpected("cut type column is not text");
    }
    for (int64_t i = 0; i < arr->length(); ++i, ++row) {
      if (!arr->IsValid(i)) {
        continue;  // empty cell: optimality
      }
      auto t = cuts::parse_cut_row_type(arr->GetView(i));
      if (!t) {
        return std::unexpected(
            std::format("row {}: cut type {}", row + 1, t.error()));
      }
      flags[row] = t->value_or(0) == cuts::cut_row_feasibility;
    }
  }
#else
  const auto type_idx = schema->get_field_index("type");
  if (type_idx < 0 || type_idx >= boundary_cut_state_start(*schema)) {
    return flags;
  }
  auto col = table.column(static_cast<std::size_t>(type_idx));
  if (col->type() != ColumnType::string) {
    auto cast = cast_chunked(col, ColumnType::string);
    if (!cast) {
      return std::unexpected(std::format("cut type column: {}", cast.error()));
    }
    col = std::move(*cast);
  }
  std::size_t row = 0;
  for (ChunkIndex ci = 0; ci < col->num_chunks(); ++ci) {
    const auto arr = std::dynamic_pointer_cast<StringArray>(col->chunk(ci));
    if (!arr) {
      return std::unexpected("cut type column is not text");
    }
    for (std::int64_t i = 0; i < arr->length(); ++i, ++row) {
      if (arr->is_null(i)) {
        continue;  // empty cell: optimality
      }
      auto t = cuts::parse_cut_row_type(arr->value(i));
      if (!t) {
        return std::unexpected(
            std::format("row {}: cut type {}", row + 1, t.error()));
      }
      flags[row] = t->value_or(0) == cuts::cut_row_feasibility;
    }
  }
#endif
  return flags;
}

// ─── Boundary-cut coefficient extraction ────────────────────────────────────

auto boundary_cut_table_problem(const std::int64_t num_rows,
                                const std::size_t num_state_cols) -> std::string
{
  if (num_rows > k_max_boundary_cut_rows) {
    return std::format(
        "boundary-cut table has {} rows, over the {}-row "
        "limit (k_max_boundary_cut_rows)",
        num_rows,
        k_max_boundary_cut_rows);
  }
  if (num_state_cols > k_max_boundary_cut_state_columns) {
    return std::format(
        "boundary-cut table has {} state columns, over the {}-column limit "
        "(k_max_boundary_cut_state_columns)",
        num_state_cols,
        k_max_boundary_cut_state_columns);
  }
  const auto coefficients =
      static_cast<std::uint64_t>(num_rows < 0 ? 0 : num_rows)
      * static_cast<std::uint64_t>(num_state_cols);
  if (coefficients > k_max_boundary_cut_coefficients) {
    return std::format(
        "boundary-cut table materialises {} coefficients "
        "({} rows x {} state columns), over the {}-entry "
        "limit (k_max_boundary_cut_coefficients)",
        coefficients,
        num_rows,
        num_state_cols,
        k_max_boundary_cut_coefficients);
  }
  return {};
}

[[nodiscard]] auto boundary_cut_coeff_stats(const std::string& filepath)
    -> flat_map<std::string, BoundaryCutCoeffStats>
{
  // Read the boundary-cut CSV with the Arrow CSV reader — same path as
  // ``load_boundary_cuts_csv`` so layout detection (CRLF / quoting / type
  // inference) stays identical.  Each trailing column is a state variable
  // (reservoir / battery name); we summarise it with the Arrow ``min_max``
  // and ``mean`` compute kernels (null-aware) over all cut rows and return
  // ``{name → {min, avg, max}}``.
  flat_map<std::string, BoundaryCutCoeffStats> stats;

  auto maybe_table = read_boundary_cuts_table(filepath);
  if (!maybe_table) {
    return stats;
  }
  const auto& table = *maybe_table;
  const auto schema = table->schema();

  // State-variable columns are every column after the structured prefix:
  // ``[phase,] [iteration,] scene, [type,] rhs, <state_vars...>``.
  const int state_var_start = boundary_cut_state_start(*schema);

  map_reserve(stats,
              static_cast<std::size_t>(schema->num_fields() - state_var_start));
  for (int fi = state_var_start; std::cmp_less(fi, schema->num_fields()); ++fi)
  {
    auto col = table->column(as_column_index(fi));
#if GTOPT_USE_ARROW
    // Cast to float64 so the walk is uniform (state columns may be
    // inferred as int64 when every coefficient is integral).
    if (col->type()->id() != arrow::Type::DOUBLE) {
      arrow::compute::CastOptions cast_opts;
      cast_opts.to_type = arrow::float64();
      auto cast_result = arrow::compute::Cast(col, cast_opts);
      if (!cast_result.ok()) {
        continue;
      }
      col = cast_result->chunked_array();
    }
#else
    auto cast_col = cast_chunked(col, ColumnType::float64);
    if (!cast_col) {
      continue;
    }
    col = std::move(*cast_col);
#endif

    // Walk every chunk accumulating min / sum / max over the valid
    // (non-null) values.  A manual walk is robust and simple for the
    // small per-column cut tables, and avoids the aggregate-kernel
    // struct-scalar plumbing.
    double sum = 0.0;
    double vmin = std::numeric_limits<double>::infinity();
    double vmax = -std::numeric_limits<double>::infinity();
    int64_t count = 0;
    for (ChunkIndex ci = 0; ci < col->num_chunks(); ++ci) {
#if GTOPT_USE_ARROW
      const auto arr =
          std::dynamic_pointer_cast<arrow::DoubleArray>(col->chunk(ci));
      if (!arr) {
        continue;
      }
      for (int64_t i = 0; i < arr->length(); ++i) {
        if (!arr->IsValid(i)) {
          continue;
        }
        const double v = arr->Value(i);
#else
      const auto arr = std::dynamic_pointer_cast<DoubleArray>(col->chunk(ci));
      if (!arr) {
        continue;
      }
      for (std::int64_t i = 0; i < arr->length(); ++i) {
        if (arr->is_null(i)) {
          continue;
        }
        const double v = arr->value(i);
#endif
        sum += v;
        vmin = std::min(vmin, v);
        vmax = std::max(vmax, v);
        ++count;
      }
    }
    if (count == 0) {
      continue;
    }
#if GTOPT_USE_ARROW
    const auto state_name = schema->field(fi)->name();
#else
    const auto state_name = schema->field(as_column_index(fi)).name;
#endif
    stats.emplace(state_name,
                  BoundaryCutCoeffStats {
                      .min = vmin,
                      .avg = sum / static_cast<double>(count),
                      .max = vmax,
                  });
  }
  return stats;
}

[[nodiscard]] auto boundary_cut_max_avg_coeff(const std::string& filepath)
    -> double
{
  double max_coeff = 0.0;
  for (const auto& [name, s] : boundary_cut_coeff_stats(filepath)) {
    max_coeff = std::max(max_coeff, std::abs(s.avg));
  }
  return max_coeff;
}

[[nodiscard]] auto boundary_cut_scene_count(const std::string& filepath)
    -> std::size_t
{
  // Pre-scan for `BoundaryCutsMode::phi_expectation`: NVarPhi = number
  // of distinct `scene` values (plane hydrologies) in the boundary-cut
  // CSV.  Same Arrow read configuration as `load_boundary_cuts_csv`, so
  // both derive the identical plane set from the identical rows.
  auto maybe_table = read_boundary_cuts_table(filepath);
  if (!maybe_table) {
    return 0;
  }
  const auto& table = *maybe_table;
#if GTOPT_USE_ARROW
  const auto scene_col = table->GetColumnByName("scene");
#else
  const auto scene_col = table->get_column("scene");
#endif
  if (!scene_col) {
    return 0;
  }
  // Feasibility rows (no α) are not plane cuts: they never size the φ
  // layout.  A malformed type column is reported by the loader.
  const auto feas = boundary_cut_feasibility_flags(*table);

  std::set<int32_t> distinct;
  std::size_t row = 0;
  for (ChunkIndex ci = 0; ci < scene_col->num_chunks(); ++ci) {
#if GTOPT_USE_ARROW
    const auto arr =
        std::dynamic_pointer_cast<arrow::Int32Array>(scene_col->chunk(ci));
    if (!arr) {
      row += static_cast<std::size_t>(scene_col->chunk(ci)->length());
      continue;
    }
    for (int64_t i = 0; i < arr->length(); ++i, ++row) {
      const bool is_feas = feas && row < feas->size() && (*feas)[row];
      if (arr->IsValid(i) && !is_feas) {
        distinct.insert(arr->Value(i));
      }
#else
    const auto arr =
        std::dynamic_pointer_cast<Int32Array>(scene_col->chunk(ci));
    if (!arr) {
      row += static_cast<std::size_t>(scene_col->chunk(ci)->length());
      continue;
    }
    for (std::int64_t i = 0; i < arr->length(); ++i, ++row) {
      const bool is_feas = feas && row < feas->size() && (*feas)[row];
      if (!arr->is_null(i) && !is_feas) {
        distinct.insert(arr->value(i));
      }
#endif
    }
  }
  return distinct.size();
}

[[nodiscard]] auto effective_scale_alpha(const PlanningLP& planning_lp,
                                         double option_scale_alpha,
                                         double cut_max_coeff) -> double
{
  if (option_scale_alpha > 0.0) {
    return option_scale_alpha;
  }

  // α carries the future cost (money), so its column scale must cover BOTH
  // regimes it couples: the cut's ``wv·efin`` coefficients AND the objective
  // scale (every other money term α is added to).  ``scale_objective()`` is
  // 1.0 for SDDP/cascade and under ``--no-scale``, so the floor only lifts on
  // the scaled monolithic LP.
  const double obj_floor =
      std::max(1.0, planning_lp.options().scale_objective());

  // α only exists when boundary cuts are installed, so this is always called
  // with a cut to scale against.  Rule (identical for MonolithicMethod and
  // SDDPMethod — the computation no longer depends on any per-method state):
  //   scale_alpha = max( scale_objective , 10^ceil(log10(max_coeff)) )
  // where max_coeff = max_i |avg(coeff_i)| over the cut state columns.  This
  // matches α to the magnitude of the cut coefficients it balances; rounding
  // up to the next power of ten keeps α at a clean decimal scale instead of
  // an arbitrary coefficient value.  A non-positive ``cut_max_coeff``
  // (unreadable / empty CSV — no usable cut) degenerates to the objective
  // floor.
  if (cut_max_coeff <= 0.0) {
    return obj_floor;
  }
  const double pow10 = std::pow(10.0, std::ceil(std::log10(cut_max_coeff)));
  return std::max(obj_floor, pow10);
}

[[nodiscard]] auto boundary_cut_scale_alpha(
    const PlanningLP& planning_lp,
    const std::string& boundary_cuts_file,
    double option_scale_alpha) -> double
{
  return effective_scale_alpha(planning_lp,
                               option_scale_alpha,
                               boundary_cut_max_avg_coeff(boundary_cuts_file));
}

}  // namespace gtopt
