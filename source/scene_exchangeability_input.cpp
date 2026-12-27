/**
 * @file      scene_exchangeability_input.cpp
 * @brief     SDDP scene exchangeability decided from the INPUT data
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See `scene_exchangeability_input.hpp` for the rules.  Implementation:
 * every scene-dependent input becomes an `Item` holding, per active
 * scenario, the cells that are compared (phase t >= 1, not overwritten
 * by a backward aperture).  Scenes are then compared item by item with
 * the first scene of each group.
 */

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_types.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/operating_map.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/scene_exchangeability_input.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

namespace
{

/// Cell key (stage uid, block uid); 0 = the table has no such column.
[[nodiscard]] constexpr std::uint64_t exch_cell_key(Uid stage,
                                                    Uid block) noexcept
{
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(stage)) << 32U)
      | static_cast<std::uint32_t>(block);
}

[[nodiscard]] constexpr Uid exch_key_stage(std::uint64_t key) noexcept
{
  return static_cast<Uid>(static_cast<std::uint32_t>(key >> 32U));
}

[[nodiscard]] constexpr Uid exch_key_block(std::uint64_t key) noexcept
{
  return static_cast<Uid>(static_cast<std::uint32_t>(key & 0xFFFFFFFFU));
}

/// Bit-exact equality, NaN equal to NaN.
[[nodiscard]] bool exch_same_value(double a, double b) noexcept
{
  if (std::isnan(a) && std::isnan(b)) {
    return true;
  }
  return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b)
      || a == b;  // +0 == -0
}

/// Which backward-aperture rule overwrites an item's cells.
enum class ExchOverwrite : std::uint8_t
{
  none,  ///< never overwritten (compared in every phase >= 1)
  profile,  ///< overwritten in every phase with apertures
  flow,  ///< as `profile`, except dependent stages of a dependent flow
};

/// One scene-dependent input: per active scenario position, the compared
/// cells.
struct ExchItem
{
  std::string label {};
  ExchOverwrite overwrite {ExchOverwrite::none};
  bool independent_hydrology {false};
  /// An absent cell reads as 0 (long-table sparse zero); else as "absent".
  bool absent_is_zero {false};
  std::vector<std::unordered_map<std::uint64_t, double>> by_pos {};
};

/// Per active stage: its phase and how apertures treat it.
struct ExchStage
{
  Uid uid {unknown_uid};
  std::size_t position {0};  ///< among active stages
  Uid phase_uid {unknown_uid};
  std::size_t phase_position {0};  ///< among active phases
  bool dependent {false};  ///< dependent-hydrology stage (mode != off)
  bool apertures {false};  ///< its phase has effective apertures
  std::vector<Uid> block_uids {};
};

/// The planning reduced to what the comparison needs.
class ExchContext
{
public:
  explicit ExchContext(const Planning& planning)
      : m_planning_(&planning)
      , m_opts_(planning.options)
  {
    const auto& sim = planning.simulation;
    // Active scenarios, in order (the inline 3-D arrays' first index).
    for (const auto& scen : sim.scenario_array) {
      if (scen.is_active()) {
        m_scen_pos_.emplace(scen.uid, m_scen_uids_.size());
        m_scen_uids_.push_back(scen.uid);
        m_scen_prob_.push_back(scen.probability_factor.value_or(1.0));
      }
    }
    // Active scenes and their active scenarios (positions).
    for (const auto& scene : sim.scene_array) {
      if (!scene.is_active()) {
        continue;
      }
      std::vector<std::size_t> positions;
      const auto first =
          std::min(scene.first_scenario, sim.scenario_array.size());
      const auto count = scene.count_scenario == std::dynamic_extent
          ? sim.scenario_array.size() - first
          : std::min(scene.count_scenario, sim.scenario_array.size() - first);
      for (std::size_t i = first; i < first + count; ++i) {
        const auto& scen = sim.scenario_array[i];
        if (scen.is_active()) {
          positions.push_back(m_scen_pos_.at(scen.uid));
        }
      }
      m_scene_uids_.push_back(scene.uid);
      m_scene_scen_.push_back(std::move(positions));
    }
    // A planning with no scene array has one implicit scene of all.
    if (sim.scene_array.empty() && !m_scen_uids_.empty()) {
      m_scene_uids_.push_back(Uid {1});
      std::vector<std::size_t> all(m_scen_uids_.size());
      for (std::size_t i = 0; i < all.size(); ++i) {
        all[i] = i;
      }
      m_scene_scen_.push_back(std::move(all));
    }
    build_stages();
  }

  [[nodiscard]] const Planning& planning() const noexcept
  {
    return *m_planning_;
  }
  [[nodiscard]] const PlanningOptionsLP& opts() const noexcept
  {
    return m_opts_;
  }
  [[nodiscard]] std::size_t num_scenarios() const noexcept
  {
    return m_scen_uids_.size();
  }
  [[nodiscard]] std::optional<std::size_t> scenario_position(
      Uid uid) const noexcept
  {
    const auto it = m_scen_pos_.find(uid);
    if (it == m_scen_pos_.end()) {
      return std::nullopt;
    }
    return it->second;
  }
  [[nodiscard]] const std::vector<Uid>& scene_uids() const noexcept
  {
    return m_scene_uids_;
  }
  [[nodiscard]] const std::vector<std::size_t>& scene_scenarios(
      std::size_t scene) const
  {
    return m_scene_scen_.at(scene);
  }
  [[nodiscard]] double scenario_probability(std::size_t pos) const
  {
    return m_scen_prob_.at(pos);
  }
  [[nodiscard]] Uid scenario_uid(std::size_t pos) const
  {
    return m_scen_uids_.at(pos);
  }
  [[nodiscard]] const std::vector<ExchStage>& stages() const noexcept
  {
    return m_stages_;
  }
  [[nodiscard]] const ExchStage* stage_by_uid(Uid uid) const noexcept
  {
    const auto it = m_stage_by_uid_.find(uid);
    return it == m_stage_by_uid_.end() ? nullptr : &m_stages_[it->second];
  }
  [[nodiscard]] const std::vector<Uid>& dependent_phases() const noexcept
  {
    return m_dependent_phases_;
  }

  /// Is the cell of @p stage (phase >= 1) compared for @p item?
  [[nodiscard]] static bool compared(const ExchItem& item,
                                     const ExchStage& stage) noexcept
  {
    if (stage.phase_position == 0) {
      return false;
    }
    switch (item.overwrite) {
      case ExchOverwrite::none:
        return true;
      case ExchOverwrite::profile:
        return !stage.apertures;
      case ExchOverwrite::flow:
        return !stage.apertures
            || (stage.dependent && !item.independent_hydrology);
    }
    return true;
  }

  /// Is a cell keyed (stage, block) compared?  Stage 0 = every stage.
  [[nodiscard]] bool compared_key(const ExchItem& item, Uid stage_uid) const
  {
    if (stage_uid == Uid {0} && stage_by_uid(Uid {0}) == nullptr) {
      return std::ranges::any_of(
          m_stages_, [&](const ExchStage& st) { return compared(item, st); });
    }
    const auto* st = stage_by_uid(stage_uid);
    return st != nullptr && compared(item, *st);
  }

private:
  void build_stages()
  {
    const auto& sim = m_planning_->simulation;
    const auto& sddp = m_planning_->options.sddp_options;
    const bool dependent_mode =
        m_opts_.sddp_dependent_hydrology_mode() != DependentHydrologyMode::off;

    // Effective aperture set of the run (sddp_options.apertures filter,
    // num_apertures = 0 disables them).
    const bool requested =
        (!sddp.apertures.has_value() || !sddp.apertures->empty())
        && sddp.num_apertures.value_or(-1) != 0;
    std::set<Uid> active_defs;
    for (const auto& ap : sim.aperture_array) {
      if (ap.is_active()
          && (!sddp.apertures.has_value()
              || std::ranges::contains(*sddp.apertures, ap.uid)))
      {
        active_defs.insert(ap.uid);
      }
    }
    const auto phase_has_apertures = [&](const Phase& phase)
    {
      if (!requested) {
        return false;
      }
      if (sim.aperture_array.empty()) {
        // One synthetic aperture per scenario, only for an explicit list
        // (`resolve_effective_apertures`); without it no aperture exists.
        return sddp.apertures.has_value();
      }
      if (phase.apertures.empty()) {
        return !active_defs.empty();
      }
      for (std::size_t i = 0; i < phase.apertures.size(); ++i) {
        const bool weighted =
            phase.aperture_probabilities.size() != phase.apertures.size()
            || phase.aperture_probabilities[i] > 0.0;
        if (weighted && active_defs.contains(phase.apertures[i])) {
          return true;
        }
      }
      return false;
    };

    const auto nblocks = sim.block_array.size();
    std::size_t active_stage_pos = 0;
    std::size_t phase_pos = 0;
    std::vector<bool> stage_seen(sim.stage_array.size(), false);
    // Default single phase over every stage when none is given.
    std::vector<Phase> phases = sim.phase_array;
    if (phases.empty()) {
      phases.push_back(Phase {});
    }
    for (const auto& phase : phases) {
      if (!phase.is_active()) {
        continue;
      }
      const auto first = std::min(phase.first_stage, sim.stage_array.size());
      const auto count = phase.count_stage == std::dynamic_extent
          ? sim.stage_array.size() - first
          : std::min(phase.count_stage, sim.stage_array.size() - first);
      const bool aps = phase_has_apertures(phase);
      // Last active stage of the phase (Phase.hydro_dependent flags it).
      std::optional<std::size_t> last_active;
      for (std::size_t i = first; i < first + count; ++i) {
        if (sim.stage_array[i].is_active()) {
          last_active = i;
        }
      }
      bool phase_dependent = false;
      for (std::size_t i = first; i < first + count; ++i) {
        const auto& stage = sim.stage_array[i];
        if (!stage.is_active() || stage_seen[i]) {
          continue;
        }
        stage_seen[i] = true;
        const bool flagged = stage.dependent_hydrology.value_or(
            phase.is_hydro_dependent() && last_active == i);
        ExchStage info {
            .uid = stage.uid,
            .position = active_stage_pos++,
            .phase_uid = phase.uid,
            .phase_position = phase_pos,
            .dependent = dependent_mode && flagged,
            .apertures = aps,
        };
        phase_dependent = phase_dependent || info.dependent;
        const auto bfirst = std::min<std::size_t>(stage.first_block, nblocks);
        const auto bcount = stage.count_block == std::dynamic_extent
            ? nblocks - bfirst
            : std::min<std::size_t>(stage.count_block, nblocks - bfirst);
        for (std::size_t b = bfirst; b < bfirst + bcount; ++b) {
          info.block_uids.push_back(sim.block_array[b].uid);
        }
        m_stage_by_uid_.emplace(info.uid, m_stages_.size());
        m_stages_.push_back(std::move(info));
      }
      if (phase_dependent) {
        m_dependent_phases_.push_back(phase.uid);
      }
      ++phase_pos;
    }
  }

  const Planning* m_planning_;
  PlanningOptionsLP m_opts_;
  std::vector<Uid> m_scen_uids_ {};
  std::vector<double> m_scen_prob_ {};
  std::unordered_map<Uid, std::size_t> m_scen_pos_ {};
  std::vector<Uid> m_scene_uids_ {};
  std::vector<std::vector<std::size_t>> m_scene_scen_ {};
  std::vector<ExchStage> m_stages_ {};
  std::unordered_map<Uid, std::size_t> m_stage_by_uid_ {};
  std::vector<Uid> m_dependent_phases_ {};
};

// ── Input tables with a scenario column ─────────────────────────────────────

/// One long table: element uid → scenario uid → (stage, block) → value.
struct ExchTable
{
  bool has_scenario {false};
  std::unordered_map<
      Uid,
      std::unordered_map<Uid, std::vector<std::pair<std::uint64_t, double>>>>
      cells {};
};

#if !GTOPT_USE_ARROW
/// The cell (@p row) of a chunked column rendered for comparison (the
/// native twin of Arrow's GetScalar(r)->ToString()).
[[nodiscard]] auto cell_text(const ChunkedArray& col, std::int64_t row)
    -> std::string
{
  for (const auto& chunk : col.chunks()) {
    if (row < chunk->length()) {
      return chunk->value_to_string(row);
    }
    row -= chunk->length();
  }
  return {};
}
#endif

/// Numeric values of a column as doubles (nulls → NaN); nullopt otherwise.
[[nodiscard]] std::optional<std::vector<double>> exch_column_values(
    const ArrowChunkedArray& col)
{
  if (!col) {
    return std::nullopt;
  }
  std::vector<double> out;
  out.reserve(static_cast<std::size_t>(col->length()));
  for (const auto& chunk : col->chunks()) {
#if GTOPT_USE_ARROW
    const auto append = [&]<typename ArrayT>
    {
      const auto& arr = static_cast<const ArrayT&>(*chunk);
      for (int64_t i = 0; i < arr.length(); ++i) {
        out.push_back(arr.IsNull(i) ? std::nan("")
                                    : static_cast<double>(arr.Value(i)));
      }
    };
    switch (chunk->type_id()) {
      case arrow::Type::INT8:
        append.operator()<arrow::Int8Array>();
        break;
      case arrow::Type::INT16:
        append.operator()<arrow::Int16Array>();
        break;
      case arrow::Type::INT32:
        append.operator()<arrow::Int32Array>();
        break;
      case arrow::Type::INT64:
        append.operator()<arrow::Int64Array>();
        break;
      case arrow::Type::FLOAT:
        append.operator()<arrow::FloatArray>();
        break;
      case arrow::Type::DOUBLE:
        append.operator()<arrow::DoubleArray>();
        break;
      default:
        return std::nullopt;
    }
#else
    const auto append = [&]<typename ArrayT>
    {
      const auto& arr = static_cast<const ArrayT&>(*chunk);
      for (int64_t i = 0; i < arr.length(); ++i) {
        out.push_back(arr.is_null(i) ? std::nan("")
                                     : static_cast<double>(arr.value(i)));
      }
    };
    switch (chunk->type()) {
      case ColumnType::int8:
        append.operator()<Int8Array>();
        break;
      case ColumnType::int16:
        append.operator()<Int16Array>();
        break;
      case ColumnType::int32:
        append.operator()<Int32Array>();
        break;
      case ColumnType::int64:
        append.operator()<Int64Array>();
        break;
      case ColumnType::float32:
        append.operator()<FloatArray>();
        break;
      case ColumnType::float64:
        append.operator()<DoubleArray>();
        break;
      default:
        return std::nullopt;
    }
#endif
  }
  return out;
}

class ExchTables
{
public:
  explicit ExchTables(const ExchContext& ctx)
      : m_ctx_(&ctx)
  {
  }

  /// The table of a file reference; nullptr when it has no scenario
  /// column or cannot be read (a note is recorded then).
  [[nodiscard]] const ExchTable* get(std::string_view owner_class,
                                     const FileSched& fsched,
                                     std::vector<std::string>& notes)
  {
    const auto ref = parse_file_sched_ref(owner_class, fsched);
    if (unsafe_table_ref(ref.class_name, ref.field_name)) {
      return nullptr;  // refused by the reader as well
    }
    const auto key = std::format("{}/{}", ref.class_name, ref.field_name);
    if (const auto it = m_tables_.find(key); it != m_tables_.end()) {
      return it->second ? &*it->second : nullptr;
    }
    auto& slot = m_tables_[key];
    const auto& opts = m_ctx_->opts();
    const auto path = build_table_path(
        opts.input_directory(), ref.class_name, ref.field_name);
    auto table = try_read_table(path,
                                opts.input_format(),
                                opts.resource_limits().input_file_cap(),
                                opts.input_options());
    if (!table) {
      notes.push_back(std::format(
          "input table {} not read ({}): not compared", key, table.error()));
      return nullptr;
    }
    ++m_read_;
    const auto& tab = *table;
#if GTOPT_USE_ARROW
    if (!tab || tab->GetColumnByName("scenario") == nullptr) {
      return nullptr;  // scenario-independent
    }
    if (!is_long_layout(tab)) {
      notes.push_back(std::format(
          "input table {} is not in long layout: not compared", key));
      return nullptr;
    }
    const auto scen = exch_column_values(tab->GetColumnByName("scenario"));
    const auto uids = exch_column_values(tab->GetColumnByName("uid"));
    const auto values = exch_column_values(tab->GetColumnByName("value"));
#else
    if (!tab || tab->get_column("scenario") == nullptr) {
      return nullptr;  // scenario-independent
    }
    if (!is_long_layout(tab)) {
      notes.push_back(std::format(
          "input table {} is not in long layout: not compared", key));
      return nullptr;
    }
    const auto scen = exch_column_values(tab->get_column("scenario"));
    const auto uids = exch_column_values(tab->get_column("uid"));
    const auto values = exch_column_values(tab->get_column("value"));
#endif
    std::optional<std::vector<double>> stages;
    std::optional<std::vector<double>> blocks;
#if GTOPT_USE_ARROW
    if (const auto col = tab->GetColumnByName("stage")) {
      stages = exch_column_values(col);
    }
    if (const auto col = tab->GetColumnByName("block")) {
      blocks = exch_column_values(col);
    }
    if (!scen || !uids || !values || (tab->GetColumnByName("stage") && !stages)
        || (tab->GetColumnByName("block") && !blocks))
    {
#else
    if (const auto col = tab->get_column("stage")) {
      stages = exch_column_values(col);
    }
    if (const auto col = tab->get_column("block")) {
      blocks = exch_column_values(col);
    }
    if (!scen || !uids || !values || (tab->get_column("stage") && !stages)
        || (tab->get_column("block") && !blocks))
    {
#endif
      notes.push_back(std::format(
          "input table {}: non-numeric index / value column: not compared",
          key));
      return nullptr;
    }
    ExchTable out;
    out.has_scenario = true;
    const auto as_uid = [](double v) -> std::optional<Uid>
    {
      if (!std::isfinite(v) || v != std::trunc(v)) {
        return std::nullopt;
      }
      return static_cast<Uid>(v);
    };
    for (std::size_t i = 0; i < uids->size(); ++i) {
      const auto u = as_uid((*uids)[i]);
      const auto s = as_uid((*scen)[i]);
      const auto st = stages ? as_uid((*stages)[i]) : std::optional<Uid> {0};
      const auto bl = blocks ? as_uid((*blocks)[i]) : std::optional<Uid> {0};
      if (!u || !s || !st || !bl) {
        continue;  // the schedule reader rejects such a row
      }
      out.cells[*u][*s].emplace_back(exch_cell_key(*st, *bl), (*values)[i]);
    }
    slot = std::move(out);
    return &*slot;
  }

  [[nodiscard]] std::size_t tables_read() const noexcept { return m_read_; }

private:
  const ExchContext* m_ctx_;
  std::map<std::string, std::optional<ExchTable>> m_tables_ {};
  std::size_t m_read_ {0};
};

// ── Items ───────────────────────────────────────────────────────────────────

class ExchItems
{
public:
  ExchItems(const ExchContext& ctx, bool read_files)
      : m_ctx_(&ctx)
      , m_tables_(ctx)
      , m_read_files_(read_files)
  {
  }

  /// Add one field of one element (any FieldSched alternative: only the
  /// 3-D array and a file with a `scenario` column are scenario-indexed).
  template<typename Sched>
  void add(std::string_view owner_class,
           Uid uid,
           std::string_view name,
           std::string_view field,
           const Sched& sched,
           ExchOverwrite overwrite = ExchOverwrite::none,
           bool independent = false)
  {
    std::visit(
        [&](const auto& val)
        {
          using V = std::remove_cvref_t<decltype(val)>;
          if constexpr (std::is_same_v<V, FileSched>) {
            if (m_read_files_) {
              add_file(
                  owner_class, uid, name, field, val, overwrite, independent);
            }
          } else if constexpr (!std::is_arithmetic_v<V>) {
            using Row = std::remove_cvref_t<decltype(*val.begin())>;
            if constexpr (!std::is_arithmetic_v<Row>) {
              using Cell = std::remove_cvref_t<decltype(*val.begin()->begin())>;
              if constexpr (!std::is_arithmetic_v<Cell>) {
                add_inline(
                    owner_class, uid, name, field, val, overwrite, independent);
              }
            }
          }
        },
        sched);
  }

  template<typename Sched>
  void add(std::string_view owner_class,
           Uid uid,
           std::string_view name,
           std::string_view field,
           const std::optional<Sched>& sched,
           ExchOverwrite overwrite = ExchOverwrite::none,
           bool independent = false)
  {
    if (sched.has_value()) {
      add(owner_class, uid, name, field, *sched, overwrite, independent);
    }
  }

  /// An item holding one value per scenario (key 0/0, every stage).
  void add_per_scenario(std::string label, std::vector<double> values)
  {
    ExchItem item {.label = std::move(label)};
    item.by_pos.resize(m_ctx_->num_scenarios());
    for (std::size_t p = 0; p < values.size() && p < item.by_pos.size(); ++p) {
      item.by_pos[p].emplace(exch_cell_key(Uid {0}, Uid {0}), values[p]);
    }
    m_items_.push_back(std::move(item));
  }

  [[nodiscard]] const std::vector<ExchItem>& items() const noexcept
  {
    return m_items_;
  }
  [[nodiscard]] std::vector<std::string>& notes() noexcept { return m_notes_; }
  [[nodiscard]] std::size_t tables_read() const noexcept
  {
    return m_tables_.tables_read();
  }

private:
  [[nodiscard]] static std::string label_of(std::string_view owner_class,
                                            Uid uid,
                                            std::string_view name,
                                            std::string_view field,
                                            std::string_view source)
  {
    return std::format(
        "{} '{}' (uid {}).{} [{}]", owner_class, name, uid, field, source);
  }

  template<typename Vec3>
  void add_inline(std::string_view owner_class,
                  Uid uid,
                  std::string_view name,
                  std::string_view field,
                  const Vec3& val,
                  ExchOverwrite overwrite,
                  bool independent)
  {
    ExchItem item {
        .label = label_of(owner_class, uid, name, field, "inline"),
        .overwrite = overwrite,
        .independent_hydrology = independent,
    };
    item.by_pos.resize(m_ctx_->num_scenarios());
    const auto& stages = m_ctx_->stages();
    for (std::size_t p = 0; p < val.size() && p < item.by_pos.size(); ++p) {
      const auto& per_stage = val[p];
      for (const auto& st : stages) {
        if (!ExchContext::compared(item, st) || st.position >= per_stage.size())
        {
          continue;
        }
        const auto& per_block = per_stage[st.position];
        for (std::size_t b = 0;
             b < per_block.size() && b < st.block_uids.size();
             ++b)
        {
          item.by_pos[p].emplace(exch_cell_key(st.uid, st.block_uids[b]),
                                 static_cast<double>(per_block[b]));
        }
      }
    }
    m_items_.push_back(std::move(item));
  }

  void add_file(std::string_view owner_class,
                Uid uid,
                std::string_view name,
                std::string_view field,
                const FileSched& fsched,
                ExchOverwrite overwrite,
                bool independent)
  {
    const auto* table = m_tables_.get(owner_class, fsched, m_notes_);
    if (table == nullptr) {
      return;
    }
    const auto ref = parse_file_sched_ref(owner_class, fsched);
    ExchItem item {
        .label =
            label_of(owner_class,
                     uid,
                     name,
                     field,
                     std::format("file {}/{}", ref.class_name, ref.field_name)),
        .overwrite = overwrite,
        .independent_hydrology = independent,
        .absent_is_zero = true,
    };
    item.by_pos.resize(m_ctx_->num_scenarios());
    const auto it = table->cells.find(ref.uid.value_or(uid));
    if (it != table->cells.end()) {
      for (const auto& [scen_uid, rows] : it->second) {
        const auto pos = m_ctx_->scenario_position(scen_uid);
        if (!pos) {
          continue;  // aperture-only scenario
        }
        for (const auto& [key, value] : rows) {
          if (m_ctx_->compared_key(item, exch_key_stage(key))) {
            item.by_pos[*pos][key] = value;
          }
        }
      }
    }
    m_items_.push_back(std::move(item));
  }

  const ExchContext* m_ctx_;
  ExchTables m_tables_;
  bool m_read_files_ {true};
  std::vector<ExchItem> m_items_ {};
  std::vector<std::string> m_notes_ {};
};

/// True when `active` is an explicit scalar 0 (element off everywhere).
template<typename A>
[[nodiscard]] bool exch_inactive(const A& active) noexcept
{
  if (!active.has_value()) {
    return false;
  }
  const auto* v = std::get_if<IntBool>(&*active);
  return v != nullptr && *v == 0;
}

void exch_collect_elements(ExchItems& items, const System& sys)
{
  for (const auto& e : sys.flow_array) {
    if (!exch_inactive(e.active)) {
      items.add(Flow::class_name.full_name(),
                e.uid,
                e.name,
                "discharge",
                e.discharge,
                ExchOverwrite::flow,
                e.independent_hydrology.value_or(false));
    }
  }
  for (const auto& e : sys.generator_profile_array) {
    if (!exch_inactive(e.active)) {
      items.add(GeneratorProfile::class_name.full_name(),
                e.uid,
                e.name,
                "profile",
                e.profile,
                ExchOverwrite::profile);
    }
  }
  for (const auto& e : sys.demand_profile_array) {
    if (!exch_inactive(e.active)) {
      items.add(DemandProfile::class_name.full_name(),
                e.uid,
                e.name,
                "profile",
                e.profile,
                ExchOverwrite::profile);
    }
  }
  for (const auto& e : sys.capacity_profile_array) {
    if (!exch_inactive(e.active)) {
      items.add(CapacityProfile::class_name.full_name(),
                e.uid,
                e.name,
                "profile",
                e.profile,
                ExchOverwrite::profile);
    }
  }
  for (const auto& e : sys.generator_array) {
    if (!exch_inactive(e.active) && e.gcost.has_value()) {
      items.add(Generator::class_name.full_name(),
                e.uid,
                e.name,
                "gcost",
                static_cast<const TBSTBRealVariant&>(*e.gcost));
    }
  }
  for (const auto& e : sys.line_array) {
    if (exch_inactive(e.active)) {
      continue;
    }
    items.add(Line::class_name.full_name(),
              e.uid,
              e.name,
              "scenario_in_service",
              e.scenario_in_service);
    if (e.dlr.has_value()) {
      for (const auto& span : e.dlr->critical_spans) {
        const auto field = [&](std::string_view f)
        {
          return std::format(
              "dlr.critical_spans[{}].{}", span.name.value_or(""), f);
        };
        const auto cls = Line::class_name.full_name();
        items.add(cls,
                  e.uid,
                  e.name,
                  field("ambient_temperature"),
                  span.ambient_temperature);
        items.add(cls, e.uid, e.name, field("wind_speed"), span.wind_speed);
        items.add(
            cls, e.uid, e.name, field("wind_direction"), span.wind_direction);
        items.add(cls,
                  e.uid,
                  e.name,
                  field("solar_irradiance"),
                  span.solar_irradiance);
        items.add(cls, e.uid, e.name, field("rating"), span.rating);
        items.add(cls,
                  e.uid,
                  e.name,
                  field("rating_emergency"),
                  span.rating_emergency);
      }
    }
  }
  for (const auto& e : sys.line_commitment_array) {
    items.add(LineCommitment::class_name.full_name(),
              e.uid,
              e.name,
              "status_cost",
              e.status_cost);
  }
}

/// Occurrences of the word `scenario` in @p text (identifier boundaries).
[[nodiscard]] std::size_t exch_count_scenario_word(std::string_view text)
{
  constexpr std::string_view word {"scenario"};
  const auto ident = [](char c)
  {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '_';
  };
  std::size_t count = 0;
  for (std::size_t pos = text.find(word); pos != std::string_view::npos;
       pos = text.find(word, pos + word.size()))
  {
    const bool left_ok = pos == 0 || !ident(text[pos - 1]);
    const auto end = pos + word.size();
    const bool right_ok = end >= text.size() || !ident(text[end]);
    count += (left_ok && right_ok) ? 1 : 0;
  }
  return count;
}

void exch_collect_user_constraints(ExchItems& items,
                                   const ExchContext& ctx,
                                   const System& sys)
{
  for (const auto& uc : sys.user_constraint_array) {
    if (!uc.active.value_or(true)) {
      continue;
    }
    const auto words = exch_count_scenario_word(uc.expression);
    if (words == 0) {
      continue;
    }
    std::vector<double> values(ctx.num_scenarios(), 1.0);
    std::string what = "scenario domain";
    try {
      const auto expr = ConstraintParser::parse(uc.name, uc.expression);
      const bool restricted = !expr.domain.scenarios.is_all;
      if (restricted) {
        for (std::size_t p = 0; p < values.size(); ++p) {
          values[p] =
              std::ranges::contains(expr.domain.scenarios.values,
                                    static_cast<int>(ctx.scenario_uid(p)))
              ? 1.0
              : 0.0;
        }
      }
      if (words > (restricted ? 1U : 0U)) {
        // `if scenario ...` (or another scenario reference): not evaluated
        // here, so every scenario is taken as different.
        what = "scenario condition (not evaluated: every scenario differs)";
        for (std::size_t p = 0; p < values.size(); ++p) {
          values[p] = static_cast<double>(ctx.scenario_uid(p));
        }
      }
    } catch (const std::exception& e) {
      items.notes().push_back(std::format(
          "UserConstraint '{}' not parsed ({}): its scenario domain is not "
          "compared",
          uc.name,
          e.what()));
      continue;
    }
    items.add_per_scenario(
        std::format("UserConstraint '{}' (uid {}) {}", uc.name, uc.uid, what),
        std::move(values));
  }
  if (sys.user_constraint_file.has_value()
      || !sys.user_constraint_files.empty())
  {
    items.notes().emplace_back(
        "user constraints read from user_constraint_file(s): their scenario "
        "domains are not compared");
  }
}

// ── Boundary cuts ───────────────────────────────────────────────────────────

/// Rows of a per-scene boundary-cut file: scene uid → sorted rows.
using ExchCutRows = std::map<Uid, std::vector<std::vector<std::string>>>;

[[nodiscard]] std::optional<ExchCutRows> exch_read_cut_rows(
    const std::filesystem::path& path, std::string& error)
{
  // The one boundary-cut reader of the solver (`read_boundary_cuts_table`):
  // the CSV `name` / `type` columns are text, which the numeric-only
  // schedule reader (`csv_read_table`) rejects; Parquet cut files too.
  auto table = read_boundary_cuts_table(path.string());
  if (!table || !*table) {
    error = table ? std::string {"empty table"} : table.error();
    return std::nullopt;
  }
  const auto& tab = *table;
#if GTOPT_USE_ARROW
  const auto scene_col = exch_column_values(tab->GetColumnByName("scene"));
  if (!scene_col) {
    error = "no numeric `scene` column";
    return std::nullopt;
  }
  std::vector<ColumnIndex> value_cols;
  for (ColumnIndex c = 0; c < tab->num_columns(); ++c) {
    const auto& name = tab->schema()->field(c)->name();
    if (name != "name" && name != "iteration" && name != "scene") {
      value_cols.push_back(c);
    }
  }
#else
  const auto scene_col = exch_column_values(tab->get_column("scene"));
  if (!scene_col) {
    error = "no numeric `scene` column";
    return std::nullopt;
  }
  std::vector<ColumnIndex> value_cols;
  for (ColumnIndex c = 0; c < tab->num_columns(); ++c) {
    const auto& name = tab->schema()->field(c).name;
    if (name != "name" && name != "iteration" && name != "scene") {
      value_cols.push_back(c);
    }
  }
#endif
  ExchCutRows rows;
  const auto n = static_cast<int64_t>(scene_col->size());
  for (int64_t r = 0; r < n; ++r) {
    const double s = (*scene_col)[static_cast<std::size_t>(r)];
    if (!std::isfinite(s)) {
      continue;
    }
    std::vector<std::string> row;
    row.reserve(value_cols.size());
    for (const auto c : value_cols) {
#if GTOPT_USE_ARROW
      const auto scalar = tab->column(c)->GetScalar(r);
      row.push_back(scalar.ok() ? (*scalar)->ToString() : std::string {});
#else
      row.push_back(cell_text(*tab->column(c), r));
#endif
    }
    rows[static_cast<Uid>(s)].push_back(std::move(row));
  }
  for (auto& [scene, list] : rows) {
    std::ranges::sort(list);
  }
  return rows;
}

/// Per-scene boundary cuts: one entry per FutureCost element read.
struct ExchBoundary
{
  std::string label {};
  ExchCutRows rows {};
};

[[nodiscard]] std::vector<ExchBoundary> exch_collect_boundary(
    const ExchContext& ctx, std::vector<std::string>& notes, bool read_files)
{
  std::vector<ExchBoundary> out;
  const auto& sys = ctx.planning().system;
  for (const auto& fc : sys.future_cost_array) {
    if (exch_inactive(fc.active) || !fc.cuts_file || fc.cuts_file->empty()) {
      continue;
    }
    const auto mode =
        fc.mode.value_or(DefaultRef<BoundaryCutsMode> {"future-cost", "mode"});
    const auto sharing =
        fc.sharing.value_or((mode == BoundaryCutsMode::combined
                             || mode == BoundaryCutsMode::average)
                                ? BoundaryCutSharingMode::shared
                                : BoundaryCutSharingMode::per_scene);
    if (mode != BoundaryCutsMode::separated
        || sharing != BoundaryCutSharingMode::per_scene)
    {
      continue;  // common to every scene
    }
    if (!read_files) {
      notes.push_back(std::format(
          "FutureCost '{}': per-scene boundary cuts not compared (files not "
          "read)",
          fc.name));
      continue;
    }
    std::filesystem::path path {*fc.cuts_file};
    if (path.is_relative()) {
      path = std::filesystem::path {ctx.opts().input_directory()} / path;
    }
    std::string error;
    auto rows = exch_read_cut_rows(path, error);
    if (!rows) {
      notes.push_back(std::format(
          "FutureCost '{}': boundary cuts '{}' not read ({}): not compared",
          fc.name,
          path.string(),
          error));
      continue;
    }
    out.push_back({
        .label = std::format("FutureCost '{}' per-scene boundary cuts ({})",
                             fc.name,
                             path.filename().string()),
        .rows = std::move(*rows),
    });
  }
  return out;
}

// ── Comparison ──────────────────────────────────────────────────────────────

/// "phases 3-5, 9" from a set of phase uids.
[[nodiscard]] std::string exch_phase_ranges(const std::set<Uid>& phases)
{
  std::string out;
  std::optional<Uid> start;
  std::optional<Uid> prev;
  const auto flush = [&]
  {
    if (!start) {
      return;
    }
    out += out.empty() ? "" : ", ";
    out += *start == *prev ? std::format("{}", *start)
                           : std::format("{}-{}", *start, *prev);
  };
  for (const auto p : phases) {
    if (prev && p == *prev + 1) {
      prev = p;
      continue;
    }
    flush();
    start = p;
    prev = p;
  }
  flush();
  return std::format("phase{} {}", phases.size() == 1 ? "" : "s", out);
}

class ExchComparer
{
public:
  ExchComparer(const ExchContext& ctx,
               const std::vector<ExchItem>& items,
               const std::vector<ExchBoundary>& boundary)
      : m_ctx_(&ctx)
      , m_items_(&items)
      , m_boundary_(&boundary)
  {
  }

  /// First difference between scenes @p a and @p b (scene positions);
  /// nullopt when they are exchangeable.
  [[nodiscard]] std::optional<std::string> differ(std::size_t a, std::size_t b)
  {
    const auto& sa = m_ctx_->scene_scenarios(a);
    const auto& sb = m_ctx_->scene_scenarios(b);
    if (sa.size() != sb.size()) {
      return std::format("{} active scenario(s) vs {}", sb.size(), sa.size());
    }
    // In-scene relative probabilities (the objective of a scene is folded
    // with its own probability, so only the ratios inside it matter).
    const auto total = [&](const auto& list)
    {
      double t = 0.0;
      for (const auto p : list) {
        t += m_ctx_->scenario_probability(p);
      }
      return t;
    };
    const double ta = total(sa);
    const double tb = total(sb);
    for (std::size_t k = 0; k < sa.size(); ++k) {
      const double ra =
          ta > 0.0 ? m_ctx_->scenario_probability(sa[k]) / ta : 0.0;
      const double rb =
          tb > 0.0 ? m_ctx_->scenario_probability(sb[k]) / tb : 0.0;
      ++m_comparisons_;
      if (std::abs(ra - rb) > 1e-12 * std::max(1.0, std::abs(ra))) {
        return std::format(
            "in-scene probability of its scenario {} is {} vs {}",
            m_ctx_->scenario_uid(sb[k]),
            rb,
            ra);
      }
    }
    for (const auto& item : *m_items_) {
      for (std::size_t k = 0; k < sa.size(); ++k) {
        if (auto d = differ_item(item, sa[k], sb[k])) {
          return d;
        }
      }
    }
    const auto& ua = m_ctx_->scene_uids()[a];
    const auto& ub = m_ctx_->scene_uids()[b];
    for (const auto& bc : *m_boundary_) {
      const auto ia = bc.rows.find(ua);
      const auto ib = bc.rows.find(ub);
      const std::size_t na = ia == bc.rows.end() ? 0 : ia->second.size();
      const std::size_t nb = ib == bc.rows.end() ? 0 : ib->second.size();
      ++m_comparisons_;
      if (na != nb || (na > 0 && ia->second != ib->second)) {
        return std::format("{}: {} cut(s) vs {}{}",
                           bc.label,
                           nb,
                           na,
                           na == nb ? " with different coefficients" : "");
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::size_t comparisons() const noexcept
  {
    return m_comparisons_;
  }

private:
  [[nodiscard]] std::optional<std::string> differ_item(const ExchItem& item,
                                                       std::size_t pa,
                                                       std::size_t pb)
  {
    const auto& ma = item.by_pos[pa];
    const auto& mb = item.by_pos[pb];
    const double absent = item.absent_is_zero ? 0.0 : std::nan("");
    std::vector<std::uint64_t> diff_keys;
    const auto check = [&](const auto& from, const auto& other)
    {
      for (const auto& [key, va] : from) {
        ++m_comparisons_;
        const auto it = other.find(key);
        const double vb = it == other.end() ? absent : it->second;
        const bool present_mismatch =
            !item.absent_is_zero && (it == other.end());
        if (present_mismatch || !exch_same_value(va, vb)) {
          diff_keys.push_back(key);
        }
      }
    };
    check(ma, mb);
    check(mb, ma);
    if (diff_keys.empty()) {
      return std::nullopt;
    }
    std::ranges::sort(diff_keys);
    const auto [first, last] = std::ranges::unique(diff_keys);
    diff_keys.erase(first, last);
    // First differing cell in stage order; the phases it spans.
    std::set<Uid> phases;
    std::uint64_t first_key = diff_keys.front();
    std::size_t first_pos = std::numeric_limits<std::size_t>::max();
    bool dependent = false;
    for (const auto key : diff_keys) {
      const auto* st = m_ctx_->stage_by_uid(exch_key_stage(key));
      const std::size_t pos = st != nullptr ? st->position : 0;
      if (st != nullptr) {
        phases.insert(st->phase_uid);
        dependent = dependent || st->dependent;
      }
      if (pos < first_pos) {
        first_key = key;
        first_pos = pos;
      }
    }
    const std::string absent_text = item.absent_is_zero ? "0" : "absent";
    const auto value_at = [&](const auto& m)
    {
      const auto it = m.find(first_key);
      return it == m.end() ? absent_text : std::format("{}", it->second);
    };
    const auto* st = m_ctx_->stage_by_uid(exch_key_stage(first_key));
    const auto where = st != nullptr
        ? std::format("{}: phase {} stage {} block {}",
                      exch_phase_ranges(phases),
                      st->phase_uid,
                      st->uid,
                      exch_key_block(first_key))
        : std::string {"every stage"};
    const bool snowmelt = dependent && item.overwrite == ExchOverwrite::flow
        && !item.independent_hydrology;
    return std::format(
        "{}{}, scenario {} vs {}: {} = {} vs {}{}",
        where,
        snowmelt ? " (deshielo / dependent-hydrology stages: each scene "
                   "keeps its own inflow in the backward apertures)"
                 : "",
        m_ctx_->scenario_uid(pb),
        m_ctx_->scenario_uid(pa),
        item.label,
        value_at(mb),
        value_at(ma),
        diff_keys.size() > 1
            ? std::format(" (+{} more cell(s))", diff_keys.size() - 1)
            : std::string {});
  }

  const ExchContext* m_ctx_;
  const std::vector<ExchItem>* m_items_;
  const std::vector<ExchBoundary>* m_boundary_;
  std::size_t m_comparisons_ {0};
};

/// Effective cut-sharing mode of the run (cascade levels inherit it).
[[nodiscard]] CutSharingMode exch_cut_sharing(const Planning& planning)
{
  const PlanningOptionsLP opts(planning.options);
  if (opts.method_type_enum() == MethodType::cascade) {
    if (const auto& m =
            planning.options.cascade_options.sddp_options.cut_sharing_mode)
    {
      return *m;
    }
  }
  return opts.sddp_cut_sharing_mode_enum();
}

[[nodiscard]] std::string exch_join_uids(std::span<const Uid> uids)
{
  std::string out;
  for (const auto u : uids) {
    out += std::format("{}{}", out.empty() ? "" : ", ", u);
  }
  return out;
}

}  // namespace

/// Elements whose LP coefficients `update_lp` re-linearises at the
/// reservoir volume of each scene's own trial state (#1006): a production
/// factor curve that depends on the volume (`production_factor_mode` not
/// `fixed`), and seepage / discharge-limit curves of two or more
/// segments.  Identical input does not make such scenes exchangeable: their
/// phase LPs drift apart during the run, so a cut of one scene can
/// overestimate another's future cost (CL-BO S2_A2_150_g650: 1 428 of
/// 20 283 shared cuts invalid under one_phi).  One "Class 'name'" label per
/// active element, the format of `forward_draw_unrewritten_data`.
[[nodiscard]] std::vector<std::string> exch_state_dependent_elements(
    const Planning& planning)
{
  const PlanningOptionsLP opts(planning.options);
  std::vector<std::string> out;
  if (opts.production_factor_mode() != ProductionFactorMode::fixed) {
    for (const auto& e : planning.system.reservoir_production_factor_array) {
      const bool curve = e.segments.size() >= 2
          || std::ranges::any_of(e.segments,
                                 [](const ProductionFactorSegment& seg)
                                 { return seg.slope != 0.0; });
      if (curve && !exch_inactive(e.active)) {
        out.push_back(std::format("ReservoirProductionFactor '{}'", e.name));
      }
    }
  }
  // Hydro OperatingMaps (turbine / pump hosts) re-linearised the same way
  // unless `fixed` (default for their `attribute` axis: `iterative`).
  for (const auto& m : planning.system.operating_map_array) {
    const auto host = enum_from_name<MapHostClass>(
        m.host_class.value_or(Name {"carrier_process"}));
    if (!host || !is_hydro_host(*host) || exch_inactive(m.active)) {
      continue;
    }
    const auto& name =
        opts.operating_map_mode() ? opts.operating_map_mode() : m.formulation;
    const auto f = name ? enum_from_name<MapFormulation>(*name)
                        : std::optional {MapFormulation::iterative};
    if (f && *f != MapFormulation::fixed) {
      out.push_back(std::format("OperatingMap '{}'", m.name));
    }
  }
  for (const auto& e : planning.system.reservoir_seepage_array) {
    if (e.segments.size() >= 2 && !exch_inactive(e.active)) {
      out.push_back(std::format("ReservoirSeepage '{}'", e.name));
    }
  }
  for (const auto& e : planning.system.reservoir_discharge_limit_array) {
    if (e.segments.size() >= 2 && !exch_inactive(e.active)) {
      out.push_back(std::format("ReservoirDischargeLimit '{}'", e.name));
    }
  }
  return out;
}

namespace
{

/// "a, b, c, d, e, … (N more)": the first five labels.
[[nodiscard]] std::string exch_join_listed(
    const std::vector<std::string>& labels)
{
  constexpr std::size_t kListed = 5;
  std::string out;
  for (std::size_t i = 0; i < labels.size(); ++i) {
    if (i == kListed) {
      out += std::format(", … ({} more)", labels.size() - kListed);
      break;
    }
    out += (i == 0 ? "" : ", ") + labels[i];
  }
  return out;
}

}  // namespace

int SceneExchangeInput::num_groups() const noexcept
{
  return group.empty() ? 0 : 1 + *std::ranges::max_element(group);
}

std::vector<int> normalize_exchange_groups(std::span<const int> labels)
{
  std::vector<int> out;
  out.reserve(labels.size());
  std::map<int, int> ids;
  for (const int g : labels) {
    const auto [it, inserted] = ids.emplace(g, static_cast<int>(ids.size()));
    out.push_back(it->second);
  }
  return out;
}

std::vector<int> intersect_exchange_groups(std::span<const int> a,
                                           std::span<const int> b)
{
  const auto n = std::min(a.size(), b.size());
  std::vector<int> out;
  out.reserve(n);
  std::map<std::pair<int, int>, int> ids;
  for (std::size_t i = 0; i < n; ++i) {
    const auto [it, inserted] =
        ids.emplace(std::pair {a[i], b[i]}, static_cast<int>(ids.size()));
    out.push_back(it->second);
  }
  return out;
}

std::vector<Uid> dependent_hydrology_phases(const Planning& planning)
{
  const ExchContext ctx(planning);
  return ctx.dependent_phases();
}

SceneExchangeInput compute_scene_exchange_groups(
    const Planning& planning, const SceneExchangeInputOptions& options)
{
  const auto t0 = std::chrono::steady_clock::now();
  SceneExchangeInput out;
  const ExchContext ctx(planning);
  out.scene_uids = ctx.scene_uids();
  out.dependent_phases = ctx.dependent_phases();

  ExchItems items(ctx, options.read_files);
  exch_collect_elements(items, planning.system);
  exch_collect_user_constraints(items, ctx, planning.system);
  const auto boundary =
      exch_collect_boundary(ctx, items.notes(), options.read_files);
  out.tables_read = items.tables_read();

  ExchComparer comparer(ctx, items.items(), boundary);
  std::vector<std::size_t> reps;  // first scene of each group
  out.group.assign(out.scene_uids.size(), 0);
  for (std::size_t s = 0; s < out.scene_uids.size(); ++s) {
    std::optional<std::string> first_reason;
    bool joined = false;
    for (std::size_t g = 0; g < reps.size(); ++g) {
      auto reason = comparer.differ(reps[g], s);
      if (!reason) {
        out.group[s] = static_cast<int>(g);
        joined = true;
        break;
      }
      if (!first_reason) {
        first_reason = std::format("scene {} vs scene {} (group {}): {}",
                                   out.scene_uids[s],
                                   out.scene_uids[reps[g]],
                                   g,
                                   *reason);
      }
    }
    if (!joined) {
      out.group[s] = static_cast<int>(reps.size());
      reps.push_back(s);
      if (first_reason) {
        out.reasons.push_back(std::move(*first_reason));
      }
    }
  }
  out.notes = std::move(items.notes());
  out.comparisons = comparer.comparisons();
  out.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  return out;
}

int check_scene_exchangeability_input(ValidationResult& result,
                                      Planning& planning)
{
  const PlanningOptionsLP opts(planning.options);
  const auto method = opts.method_type_enum();
  if (method != MethodType::sddp && method != MethodType::cascade) {
    return 0;
  }

  // Deshielo / dependent-hydrology phases: always a warning (cheap: the
  // phase and stage flags only).
  if (const auto dep = dependent_hydrology_phases(planning); !dep.empty()) {
    result.add_warning(std::format(
        "deshielo / hydro-dependent apertures detected in phases {}: in "
        "those stages every backward aperture keeps the scene's own inflow "
        "(Phase.hydro_dependent / Stage.dependent_hydrology), an incorrect "
        "stochastic model; rebuild the case with the converter default "
        "(stagewise-independent apertures)",
        exch_join_uids(dep)));
  }

  const auto sharing = exch_cut_sharing(planning);
  if (sharing != CutSharingMode::one_phi
      && sharing != CutSharingMode::exchangeable)
  {
    return 0;
  }
  if (!runs_input_exchangeability_check(opts.sddp_exchangeability_check())) {
    return 0;
  }

  auto exch = compute_scene_exchange_groups(planning);
  if (exch.scene_uids.size() <= 1) {
    return 0;
  }
  const auto sharing_name = enum_name(sharing);
  std::string group_list;
  for (const int x : exch.group) {
    if (!group_list.empty()) {
      group_list += ' ';
    }
    group_list += std::to_string(x);
  }
  SPDLOG_INFO(
      "Exchangeability (input): {} scene(s) in {} group(s) [{}] in {:.3f} s "
      "({} values compared, {} table(s) read)",
      exch.scene_uids.size(),
      exch.num_groups(),
      group_list,
      exch.seconds,
      exch.comparisons,
      exch.tables_read);
  for (const auto& note : exch.notes) {
    result.add_warning(std::format("exchangeability (input): {}", note));
  }

  // Declared groups: every active scene must carry one, and two scenes of
  // one declared group must be in one computed group.
  auto& scenes = planning.simulation.scene_array;
  std::vector<Scene*> active;
  for (auto& scene : scenes) {
    if (scene.is_active()) {
      active.push_back(&scene);
    }
  }
  const bool any_declared = std::ranges::any_of(
      active, [](const Scene* s) { return s->exchange_group.has_value(); });
  std::vector<int> final_group = exch.group;
  if (any_declared && active.size() == exch.scene_uids.size()) {
    std::vector<int> labels;
    for (const auto* s : active) {
      if (!s->exchange_group.has_value()) {
        result.add_error(std::format(
            "Scene uid {}: exchange_group missing while other scenes declare "
            "one (declare it on every active scene or on none)",
            s->uid));
        return 0;
      }
      labels.push_back(*s->exchange_group);
    }
    const auto declared = normalize_exchange_groups(labels);
    const ExchContext ctx(planning);
    for (std::size_t i = 0; i < declared.size(); ++i) {
      for (std::size_t j = 0; j < i; ++j) {
        if (declared[i] != declared[j] || exch.group[i] == exch.group[j]) {
          continue;
        }
        // Declared together, separated by the data: name the difference.
        ExchItems items(ctx, /*read_files=*/true);
        exch_collect_elements(items, planning.system);
        exch_collect_user_constraints(items, ctx, planning.system);
        const auto boundary =
            exch_collect_boundary(ctx, items.notes(), /*read_files=*/true);
        ExchComparer comparer(ctx, items.items(), boundary);
        const auto reason = comparer.differ(j, i);
        result.add_error(std::format(
            "Scene.exchange_group: scenes {} and {} are declared exchangeable "
            "(group {}) but their input data differ: {}",
            exch.scene_uids[j],
            exch.scene_uids[i],
            labels[i],
            reason.value_or("(difference not located)")));
        return exch.num_groups();
      }
    }
    final_group = declared;
  } else {
    // Write the computed groups where the SDDP method reads them.
    for (std::size_t i = 0; i < active.size() && i < exch.group.size(); ++i) {
      active[i]->exchange_group = exch.group[i];
    }
  }

  // State-dependent coefficients (#1006): equal input is not enough, the
  // scenes' LPs are re-linearised at their own trial states.  one_phi is
  // the user's choice: a warning (the shared cuts are an approximation,
  // PLP-like), then the group check below; exchangeable falls back to one
  // group per scene (no cut is shared), with a warning.
  if (const auto state_dep = exch_state_dependent_elements(planning);
      !state_dep.empty())
  {
    const auto listed = exch_join_listed(state_dep);
    if (sharing == CutSharingMode::one_phi) {
      result.add_warning(std::format(
          "cut_sharing_mode = one_phi: the LP coefficients of {} depend on "
          "the reservoir volume and are re-linearised at each scene's own "
          "trial state, so the scenes' phase LPs differ during the run "
          "(#1006).  one_phi is kept as requested: the cuts are shared "
          "across all scenes, an approximation (PLP-like) that is exact "
          "only for the scene that built them.  cut_sharing_mode = "
          "multicut, or production_factor_mode = fixed and single-segment "
          "curves, keep them exact",
          listed));
    } else {
      result.add_warning(std::format(
          "cut_sharing_mode = exchangeable: the LP coefficients of {} depend "
          "on the reservoir volume and are re-linearised at each scene's "
          "own trial state, so no two scenes stay exchangeable during the "
          "run (#1006); every scene gets its own exchange group (no cut is "
          "shared){}",
          listed,
          any_declared ? ", overriding the declared Scene.exchange_group"
                       : ""));
      for (std::size_t i = 0; i < active.size(); ++i) {
        active[i]->exchange_group = static_cast<int>(i);
      }
      return static_cast<int>(active.size());
    }
  }

  const auto num =
      final_group.empty() ? 0 : 1 + *std::ranges::max_element(final_group);
  if (sharing == CutSharingMode::one_phi && num > 1) {
    std::string details;
    for (const auto& r : exch.reasons) {
      details += "\n  " + r;
    }
    if (exch.reasons.empty()) {
      details = "\n  (declared exchange_group values differ)";
    }
    result.add_warning(std::format(
        "cut_sharing_mode = one_phi: the scenes are not all exchangeable "
        "({} groups; a cut of one scene is not exact for another).  one_phi "
        "is kept as requested: the cuts are shared across all scenes, an "
        "approximation (PLP-like).  cut_sharing_mode = exchangeable (cuts "
        "shared inside each group) or multicut keep them exact.  "
        "Differences:{}",
        num,
        details));
  } else if (num > 1) {
    for (const auto& r : exch.reasons) {
      SPDLOG_INFO("Exchangeability (input): split: {}", r);
    }
  }
  SPDLOG_DEBUG("Exchangeability (input): cut_sharing_mode = {}", sharing_name);
  return num;
}

}  // namespace gtopt
