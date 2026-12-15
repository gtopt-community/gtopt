/**
 * @file      validate_planning_bounds.cpp
 * @brief     Load-time bound-consistency check of a Planning
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements `check_bound_consistency()`: one pass over the EFFECTIVE
 * per-(stage, block) bounds of every element — scalar, inline and
 * file-backed schedules alike — looking for bound pairs that make the LP
 * infeasible by construction:
 *
 *   - Generator      pmin > min(capacity, pmax)   (hard pmin only)
 *   - Commitment     committed floor > generator pmax on a must-run /
 *                    fixed-on block; initial_power < 0; initial_power
 *                    above the first-block pmax beyond the ramp-down;
 *   - Demand         lmin > min(capacity, lmax)   (lmax > 0)
 *   - Line           -tmax_ba > tmax_ab, min_flow > max_flow,
 *                    min_rating > max_rating (normal / overload / outage)
 *   - Reservoir      emin > min(capacity, emax),
 *                    efin > emax(last block) (hard efin), fmin > fmax
 *   - Battery        same as Reservoir + pmin_charge > pmax_charge,
 *                    pmin_discharge > pmax_discharge; an `efin == eini`
 *                    close on a first-phase stage that cannot charge
 *                    (pmax_charge = 0 on every block) with eini > 0 and
 *                    a standing loss > 0
 *   - Waterway       fmin > min(capacity, fmax)   (hard fmin only)
 *   - ReserveProv.   urmin > urmax, drmin > drmax
 *
 * Feasible-but-suspicious data are reported as warnings whatever the
 * mode: pmax above capacity, a commitment floor above pmax on a block
 * where the unit may stay off (it can never start there), a must-run
 * unit with pmax = 0, initial_power above the first-block pmax, a
 * block-1 floor out of ramp reach from initial_power, eini outside
 * [emin, emax] (the start volume can spill / discharge in block 1).
 *
 * The daily CEN case spent 30–57 min building a 1M-column LP to
 * learn that one must-run unit had pmin 26.29 against capacity 25; this
 * scan finds it by name in about a second.
 *
 * File-backed schedules are read here once per table (long layout
 * `[stage,] [block,] uid, value`; an absent cell of a listed uid is 0,
 * the long-format zero-drop convention the LP reader applies).  A table
 * that cannot be read, a uid missing from its table or a table with a
 * `scenario` column leaves that bound unknown: it is skipped here and the
 * LP build reports it as before.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_input_guards.hpp>
#include <gtopt/arrow_types.hpp>
#include <gtopt/battery_charge_source.hpp>
#include <gtopt/cycle_close.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/storage_state_defaults.hpp>
#include <gtopt/turbine.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/validation/check_runner.hpp>

namespace gtopt
{

namespace
{

/// True when @p lo exceeds @p hi beyond a relative/absolute slack of 1e-6.
[[nodiscard]] bool exceeds(double lo, double hi) noexcept
{
  return lo > hi + (1e-6 * std::max(1.0, std::abs(hi)));
}

/// One active stage of the simulation, in LP order.
struct StageInfo
{
  Uid uid {unknown_uid};
  bool chronological {false};
  std::vector<Uid> block_uids {};
  std::vector<double> durations {};
  bool first_phase {true};  ///< in the first (active) phase
  bool cycle_grouped {false};  ///< `Stage.cycle_group` set
  bool periodic {false};  ///< `Stage::is_periodic()`
  std::optional<double> period_hours {};  ///< `Stage.period_hours`
  bool point_sampling {false};  ///< point-sampled stage (banded balance)
};

/// One long-layout input table: uid → (stage, block) key → value.
struct BoundTable
{
  bool has_stage {false};
  bool has_block {false};
  std::unordered_map<Uid, std::unordered_map<std::uint64_t, double>> cells {};
};

[[nodiscard]] constexpr std::uint64_t cell_key(Uid stage, Uid block) noexcept
{
  return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(stage)) << 32U)
      | static_cast<std::uint32_t>(block);
}

/// Numeric values of an Arrow column as doubles (nulls → NaN).
/// `nullopt` for a non-numeric column.  Integer columns are int32 here:
/// the table is normalised when it is loaded.
[[nodiscard]] std::optional<std::vector<double>> column_values(
    const ArrowChunkedArray& col)
{
  std::vector<double> out;
  out.reserve(static_cast<std::size_t>(col->length()));
  const auto append = [&out]<typename ArrayT>(const arrow::Array& chunk)
  {
    const auto& arr = static_cast<const ArrayT&>(chunk);
    for (int64_t i = 0; i < arr.length(); ++i) {
      out.push_back(arr.IsNull(i) ? std::nan("")
                                  : static_cast<double>(arr.Value(i)));
    }
  };
  for (const auto& chunk : col->chunks()) {
    switch (chunk->type_id()) {
      case arrow::Type::INT32:
        append.operator()<arrow::Int32Array>(*chunk);
        break;
      case arrow::Type::FLOAT:
        append.operator()<arrow::FloatArray>(*chunk);
        break;
      case arrow::Type::DOUBLE:
        append.operator()<arrow::DoubleArray>(*chunk);
        break;
      default:
        return std::nullopt;
    }
  }
  return out;
}

/// Index a long-layout table; `nullopt` when it is not usable here.
[[nodiscard]] std::optional<BoundTable> index_table(const ArrowTable& table)
{
  if (!table || !is_long_layout(table)
      || table->GetColumnByName("scenario") != nullptr)
  {
    return std::nullopt;
  }
  const auto uids = column_values(table->GetColumnByName("uid"));
  const auto values = column_values(table->GetColumnByName("value"));
  if (!uids || !values) {
    return std::nullopt;
  }
  std::optional<std::vector<double>> stages;
  std::optional<std::vector<double>> blocks;
  BoundTable out;
  if (const auto col = table->GetColumnByName("stage")) {
    stages = column_values(col);
    if (!stages) {
      return std::nullopt;
    }
    out.has_stage = true;
  }
  if (const auto col = table->GetColumnByName("block")) {
    blocks = column_values(col);
    if (!blocks) {
      return std::nullopt;
    }
    out.has_block = true;
  }
  const std::span<const double> uid_col {uids->data(), uids->size()};
  const std::span<const double> value_col {values->data(), values->size()};
  const std::span<const double> stage_col = stages
      ? std::span<const double> {stages->data(), stages->size()}
      : std::span<const double> {};
  const std::span<const double> block_col = blocks
      ? std::span<const double> {blocks->data(), blocks->size()}
      : std::span<const double> {};
  for (std::size_t i = 0; i < uid_col.size(); ++i) {
    // A null / NaN / fractional / out-of-int32 uid, stage or block cell is
    // skipped (the bound stays unknown) -- the schedule reader rejects
    // such a file when the LP is built.
    const auto uid = checked_integral<Uid>(uid_col[i]);
    const auto stage = stage_col.empty() ? std::optional<Uid> {0}
                                         : checked_integral<Uid>(stage_col[i]);
    const auto block = block_col.empty() ? std::optional<Uid> {0}
                                         : checked_integral<Uid>(block_col[i]);
    if (!uid || !stage || !block) {
      continue;
    }
    out.cells[*uid][cell_key(*stage, *block)] = value_col[i];
  }
  return out;
}

/// A field schedule resolved for one element.
class Sched
{
public:
  enum class Kind : std::uint8_t
  {
    unset,  ///< field not given
    unknown,  ///< file not readable / uid missing: skipped
    scalar,
    grid,  ///< inline vector: [stage][block] or [stage]
    file,
  };

  Kind kind {Kind::unset};
  double scalar {0.0};
  std::vector<std::vector<double>> grid {};
  bool per_stage {false};
  const std::unordered_map<std::uint64_t, double>* cells {nullptr};
  bool file_has_stage {false};
  bool file_has_block {false};
  std::string source {};

  [[nodiscard]] bool given() const noexcept
  {
    return kind == Kind::scalar || kind == Kind::grid || kind == Kind::file;
  }

  /// Value at active stage @p t (position) / block @p b (position within
  /// the stage); `nullopt` when unset, unknown, out of range or NaN.
  [[nodiscard]] std::optional<double> at(const StageInfo& st,
                                         std::size_t t,
                                         std::size_t b) const
  {
    std::optional<double> v;
    switch (kind) {
      case Kind::scalar:
        v = scalar;
        break;
      case Kind::grid:
        if (t < grid.size()) {
          const auto& row = grid[t];
          const auto idx = per_stage ? std::size_t {0} : b;
          if (idx < row.size()) {
            v = row[idx];
          }
        }
        break;
      case Kind::file: {
        const auto stage = file_has_stage ? st.uid : Uid {0};
        const auto block = (file_has_block && b < st.block_uids.size())
            ? st.block_uids[b]
            : Uid {0};
        const auto it = cells->find(cell_key(stage, block));
        v = (it != cells->end()) ? it->second : 0.0;  // sparse zero
        break;
      }
      case Kind::unset:
      case Kind::unknown:
        break;
    }
    if (v && std::isnan(*v)) {
      return std::nullopt;
    }
    return v;
  }
};

/// Resolves the field schedules of the elements against the simulation
/// and the input directory.
class Resolver
{
public:
  explicit Resolver(const Planning& planning)
  {
    const PlanningOptionsLP opts(planning.options);
    m_input_dir_ = std::string(opts.input_directory());
    m_parquet_first_ = opts.input_format() == "parquet";
    m_input_options_ = opts.input_options();
    m_max_bytes_ = opts.resource_limits().effective_max_input_file_size();
    const auto& sim = planning.simulation;
    const auto nblocks = sim.block_array.size();
    std::size_t first_phase_end = sim.stage_array.size();
    if (const auto it = std::ranges::find_if(
            sim.phase_array, [](const Phase& ph) { return ph.is_active(); });
        it != sim.phase_array.end() && it->count_stage != std::dynamic_extent)
    {
      first_phase_end = it->first_stage + it->count_stage;
    }
    for (std::size_t si = 0; si < sim.stage_array.size(); ++si) {
      const auto& stage = sim.stage_array[si];
      if (!stage.is_active()) {
        continue;
      }
      StageInfo info {
          .uid = stage.uid,
          .chronological = stage.chronological.value_or(false),
          .first_phase = si < first_phase_end,
          .cycle_grouped = stage.cycle_group.has_value(),
          .periodic = stage.is_periodic(),
          .period_hours = stage.period_hours,
          .point_sampling = stage.sampling.value_or("block") == "point",
      };
      const auto first = std::min<std::size_t>(stage.first_block, nblocks);
      const auto count = stage.count_block == std::dynamic_extent
          ? nblocks - first
          : std::min<std::size_t>(stage.count_block, nblocks - first);
      for (std::size_t i = first; i < first + count; ++i) {
        info.block_uids.push_back(sim.block_array[i].uid);
        info.durations.push_back(sim.block_array[i].duration);
      }
      m_stages_.push_back(std::move(info));
    }
  }

  [[nodiscard]] const std::vector<StageInfo>& stages() const noexcept
  {
    return m_stages_;
  }

  [[nodiscard]] std::size_t tables_read() const
  {
    const std::scoped_lock lock(m_tables_mutex_);
    return m_tables_.size();
  }

  /// Resolve an optional schedule of element @p uid of @p owner_class.
  template<typename T, typename Vec>
  [[nodiscard]] Sched resolve(std::string_view owner_class,
                              Uid uid,
                              const std::optional<FieldSched<T, Vec>>& fs)
  {
    Sched out;
    if (!fs) {
      return out;
    }
    std::visit(
        [&](const auto& val)
        {
          using V = std::remove_cvref_t<decltype(val)>;
          if constexpr (std::is_same_v<V, FileSched>) {
            resolve_file(out, owner_class, uid, val);
          } else if constexpr (std::is_arithmetic_v<V>) {
            out.kind = Sched::Kind::scalar;
            out.scalar = static_cast<double>(val);
            out.source = "scalar";
          } else {
            out.kind = Sched::Kind::grid;
            out.source = "inline";
            for (const auto& row : val) {
              using R = std::remove_cvref_t<decltype(row)>;
              if constexpr (std::is_arithmetic_v<R>) {
                out.per_stage = true;
                out.grid.push_back({static_cast<double>(row)});
              } else {
                std::vector<double> r;
                r.reserve(row.size());
                for (const auto& x : row) {
                  r.push_back(static_cast<double>(x));
                }
                out.grid.push_back(std::move(r));
              }
            }
          }
        },
        *fs);
    return out;
  }

private:
  void resolve_file(Sched& out,
                    std::string_view owner_class,
                    Uid uid,
                    const FileSched& fsched)
  {
    const auto ref = parse_file_sched_ref(owner_class, fsched);
    out.kind = Sched::Kind::unknown;
    if (unsafe_table_ref(ref.class_name, ref.field_name)) {
      // Never read outside the input directory; the table reader reports
      // the reference as an error when the LP is built.
      out.source = std::format("file {} (refused)", fsched);
      return;
    }
    const auto path =
        build_table_path(m_input_dir_, ref.class_name, ref.field_name).string();
    out.source = std::format("file {}/{}", ref.class_name, ref.field_name);
    out.kind = Sched::Kind::unknown;

    // Each table is read once, by the first worker that needs it; the
    // others wait on its once_flag.  Entries are never erased, so the
    // `cells` pointers handed out stay valid for the checker's life.
    TableEntry* entry = nullptr;
    {
      const std::scoped_lock lock(m_tables_mutex_);
      auto& slot = m_tables_[path];
      if (!slot) {
        slot = std::make_unique<TableEntry>();
      }
      entry = slot.get();
    }
    std::call_once(entry->once, [&] { entry->table = load(path); });
    if (!entry->table) {
      return;
    }
    const auto& table = *entry->table;
    const auto cit = table.cells.find(ref.uid.value_or(uid));
    if (cit == table.cells.end()) {
      return;
    }
    out.kind = Sched::Kind::file;
    out.cells = &cit->second;
    out.file_has_stage = table.has_stage;
    out.file_has_block = table.has_block;
  }

  [[nodiscard]] std::optional<BoundTable> load(const std::string& path) const
  {
    const auto max_bytes = m_max_bytes_;
    const std::filesystem::path fpath {path};
    const bool parquet_first = m_parquet_first_;
    const auto& input = m_input_options_;
    auto table = parquet_first ? parquet_read_table(fpath, {}, max_bytes)
                               : csv_read_table(fpath, {}, max_bytes, input);
    if (!table) {
      table = parquet_first ? csv_read_table(fpath, {}, max_bytes, input)
                            : parquet_read_table(fpath, {}, max_bytes);
    }
    if (!table) {
      SPDLOG_DEBUG(
          "Bound check: cannot read '{}': {} (skipped)", path, table.error());
      return std::nullopt;
    }
    // Every integer column of any width becomes int32 (range-checked),
    // as for the schedule reader; an out-of-range index skips the check.
    ArrowTable normalized;
    try {
      normalized = normalize_integer_columns_to_int32(*table, path);
    } catch (const std::runtime_error& e) {
      SPDLOG_DEBUG("Bound check: '{}': {} (skipped)", path, e.what());
      return std::nullopt;
    }
    auto indexed = index_table(normalized);
    if (!indexed) {
      SPDLOG_DEBUG(
          "Bound check: '{}' is not a (stage, block) long table (skipped)",
          path);
    }
    return indexed;
  }

  std::string m_input_dir_ {};
  bool m_parquet_first_ {true};
  InputOptions m_input_options_ {};
  std::optional<std::uint64_t> m_max_bytes_ {};
  /// One input table, loaded once (thread-safe, see `resolve_file`).
  struct TableEntry
  {
    std::once_flag once;
    std::optional<BoundTable> table {};
  };

  std::vector<StageInfo> m_stages_ {};
  mutable std::mutex m_tables_mutex_ {};
  std::map<std::string, std::unique_ptr<TableEntry>> m_tables_ {};
};

/// One (element, check) finding, aggregated over its offending blocks.
struct BoundFinding
{
  bool inversion {true};  ///< infeasible by construction (else suspect)
  std::string element {};  ///< `Generator 'G1' (uid 3)`
  std::string check {};  ///< check id, also the suspect category
  std::string text {};  ///< first offending block, values and sources
  std::size_t blocks {0};  ///< offending (stage, block) count
  double gap {0.0};  ///< largest violation
};

/// Collects findings keyed by (element, check).
class Findings
{
public:
  /// Record one offending block; @p text is built only on first use.
  template<typename TextFn>
  void add(bool inversion,
           const std::string& element,
           std::string_view check,
           double gap,
           TextFn&& text)
  {
    auto key = std::format("{}|{}", element, check);
    auto it = m_index_.find(key);
    if (it == m_index_.end()) {
      it = m_index_.emplace(std::move(key), m_items_.size()).first;
      m_items_.push_back(BoundFinding {
          .inversion = inversion,
          .element = element,
          .check = std::string(check),
          .text = std::forward<TextFn>(text)(),
      });
    }
    auto& f = m_items_[it->second];
    ++f.blocks;
    f.gap = std::max(f.gap, gap);
  }

  [[nodiscard]] const std::vector<BoundFinding>& items() const noexcept
  {
    return m_items_;
  }

  /// Append the findings of a later scan: a new (element, check) key
  /// keeps its first text, a repeated one adds its block count and
  /// widens the gap — the same as if one scan had seen both.
  void merge(const Findings& other)
  {
    for (const auto& f : other.m_items_) {
      auto key = std::format("{}|{}", f.element, f.check);
      const auto it = m_index_.find(key);
      if (it == m_index_.end()) {
        m_index_.emplace(std::move(key), m_items_.size());
        m_items_.push_back(f);
        continue;
      }
      auto& mine = m_items_[it->second];
      mine.blocks += f.blocks;
      mine.gap = std::max(mine.gap, f.gap);
    }
  }

private:
  std::vector<BoundFinding> m_items_ {};
  std::unordered_map<std::string, std::size_t> m_index_ {};
};

[[nodiscard]] std::string where(const StageInfo& st, std::size_t b)
{
  return std::format("stage {} block {}",
                     st.uid,
                     b < st.block_uids.size() ? st.block_uids[b] : Uid {0});
}

template<typename E>
[[nodiscard]] std::string label(std::string_view cls, const E& e)
{
  return std::format("{} '{}' (uid {})", cls, e.name, e.uid);
}

/// True unless the `active` schedule resolves to 0 at stage @p t.
[[nodiscard]] bool bounds_active_at(const Sched& active,
                                    const StageInfo& st,
                                    std::size_t t)
{
  const auto v = active.at(st, t, 0);
  return !v || *v != 0.0;
}

/// min(capacity, schedule) with the source of the binding term.
struct Bound
{
  std::optional<double> value {};
  std::string name {};  ///< `Generator.pmax` or `Generator.capacity`
  std::string source {};  ///< `scalar`, `inline`, `file <Class>/<field>`
};

[[nodiscard]] Bound upper_of(const Sched& sched,
                             const Sched& cap,
                             const StageInfo& st,
                             std::size_t t,
                             std::size_t b,
                             std::string_view cls,
                             std::string_view field)
{
  Bound out;
  if (const auto v = sched.at(st, t, b)) {
    out.value = v;
    out.name = std::format("{}.{}", cls, field);
    out.source = sched.source;
  }
  if (const auto c = cap.at(st, t, b); c && (!out.value || *c < *out.value)) {
    out.value = c;
    out.name = std::format("{}.capacity", cls);
    out.source = cap.source;
  }
  return out;
}

/// True when the capacity term is a fixed installed value (no expansion).
template<typename E>
[[nodiscard]] bool fixed_capacity(const E& e) noexcept
{
  return !e.expcap.has_value() && !e.expmod.has_value();
}

struct GenScheds
{
  Sched active;
  Sched pmin;
  Sched pmax;
  Sched capacity;
  Sched pmin_fcost;
};

/// The element classes the bound check scans, in output order.
enum class BoundClass : std::uint8_t
{
  generator,
  commitment,
  demand,
  line,
  reservoir,
  battery,
  waterway,
  reserve_provision,
};

inline constexpr std::array kBoundClasses {
    BoundClass::generator,
    BoundClass::commitment,
    BoundClass::demand,
    BoundClass::line,
    BoundClass::reservoir,
    BoundClass::battery,
    BoundClass::waterway,
    BoundClass::reserve_provision,
};

/// Resolved Generator schedules (read by the generator and commitment
/// scans), indexed like `generator_array`.
[[nodiscard]] GenScheds resolve_gen_scheds(Resolver& res, const Generator& g)
{
  constexpr std::string_view cls = Generator::class_name.full_name();
  return GenScheds {
      .active = res.resolve(cls, g.uid, g.active),
      .pmin = res.resolve(cls, g.uid, g.pmin),
      .pmax = res.resolve(cls, g.uid, g.pmax),
      .capacity =
          fixed_capacity(g) ? res.resolve(cls, g.uid, g.capacity) : Sched {},
      .pmin_fcost = res.resolve(cls, g.uid, g.pmin_fcost),
  };
}

/**
 * One scan of the bound check: the elements [begin, end) of one class,
 * with its own findings.  Several scans share the (thread-safe)
 * `Resolver` and the generator schedules; their findings are merged in
 * (class, range) order, which reproduces the serial scan exactly.
 */
class BoundChecker
{
public:
  BoundChecker(const Planning& planning,
               Resolver& res,
               const std::vector<GenScheds>& gens)
      : m_system_(&planning.system)
      , m_res_(&res)
      , m_gens_(&gens)
  {
    const PlanningOptionsLP opts(planning.options);
    m_auto_relax_close_ = opts.auto_relax_unchargeable_close();
    m_periodic_storage_ = opts.periodic_storage();
    m_battery_loss_ = opts.battery_annual_standing_loss();
  }

  /// Number of elements of @p cls.
  [[nodiscard]] std::size_t class_size(BoundClass cls) const noexcept
  {
    const auto& sys = *m_system_;
    switch (cls) {
      case BoundClass::generator:
        return sys.generator_array.size();
      case BoundClass::commitment:
        return sys.commitment_array.size();
      case BoundClass::demand:
        return sys.demand_array.size();
      case BoundClass::line:
        return sys.line_array.size();
      case BoundClass::reservoir:
        return sys.reservoir_array.size();
      case BoundClass::battery:
        return sys.battery_array.size();
      case BoundClass::waterway:
        return sys.waterway_array.size();
      case BoundClass::reserve_provision:
        return sys.reserve_provision_array.size();
    }
    return 0;
  }

  /// Scan the elements [begin, end) of @p cls.
  void run(BoundClass cls, std::size_t begin, std::size_t end)
  {
    m_begin_ = begin;
    m_end_ = end;
    switch (cls) {
      case BoundClass::generator:
        check_generators();
        break;
      case BoundClass::commitment:
        check_commitments();
        break;
      case BoundClass::demand:
        check_demands();
        break;
      case BoundClass::line:
        check_lines();
        break;
      case BoundClass::reservoir:
        check_reservoirs();
        break;
      case BoundClass::battery:
        check_batteries();
        break;
      case BoundClass::waterway:
        check_waterways();
        break;
      case BoundClass::reserve_provision:
        check_reserve_provisions();
        break;
    }
  }

  [[nodiscard]] const Findings& findings() const noexcept { return m_out_; }

private:
  /// The elements [m_begin_, m_end_) of @p arr.
  template<typename E>
  [[nodiscard]] std::span<const E> slice(const Array<E>& arr) const noexcept
  {
    const auto first = std::min(m_begin_, arr.size());
    const auto last = std::min(m_end_, arr.size());
    return std::span<const E>(arr).subspan(first, last - first);
  }

  /// Visit every (active stage, block) of an element active there.
  template<typename Fn>
  void for_blocks(const Sched& active, const Fn& fn) const
  {
    const auto& stages = m_res_->stages();
    for (std::size_t t = 0; t < stages.size(); ++t) {
      const auto& st = stages[t];
      if (!bounds_active_at(active, st, t)) {
        continue;
      }
      for (std::size_t b = 0; b < st.block_uids.size(); ++b) {
        fn(st, t, b);
      }
    }
  }

  /// Generic `lo <= hi` pair check (both must be known).
  void pair_check(const std::string& elem,
                  std::string_view check,
                  const StageInfo& st,
                  std::size_t b,
                  std::string_view lo_name,
                  double lo,
                  std::string_view lo_src,
                  std::string_view hi_name,
                  double hi,
                  std::string_view hi_src,
                  bool inversion = true)
  {
    if (!exceeds(lo, hi)) {
      return;
    }
    m_out_.add(inversion,
               elem,
               check,
               lo - hi,
               [&]
               {
                 return std::format("{} {} [{}] > {} {} [{}] at {}",
                                    lo_name,
                                    lo,
                                    lo_src,
                                    hi_name,
                                    hi,
                                    hi_src,
                                    where(st, b));
               });
  }

  void check_generators()
  {
    const auto& gens = m_system_->generator_array;
    const auto last = std::min(m_end_, gens.size());
    for (std::size_t gi = std::min(m_begin_, last); gi < last; ++gi) {
      const auto& g = gens[gi];
      constexpr std::string_view cls = Generator::class_name.full_name();
      const auto& gs = (*m_gens_)[gi];
      if (!gs.pmin.given() && !gs.pmax.given()) {
        continue;
      }
      const auto elem = label(cls, g);
      for_blocks(gs.active,
                 [&](const StageInfo& st, std::size_t t, std::size_t b)
                 {
                   const auto pmax_s = gs.pmax.at(st, t, b);
                   const auto cap = gs.capacity.at(st, t, b);
                   if (pmax_s && cap && exceeds(*pmax_s, *cap)) {
                     pair_check(elem,
                                "Generator.pmax above Generator.capacity",
                                st,
                                b,
                                "Generator.pmax",
                                *pmax_s,
                                gs.pmax.source,
                                "Generator.capacity",
                                *cap,
                                gs.capacity.source,
                                /*inversion=*/false);
                   }
                   const auto pmin = gs.pmin.at(st, t, b);
                   if (!pmin || *pmin <= 0.0) {
                     return;
                   }
                   if (gs.pmin_fcost.at(st, t, b).value_or(0.0) > 0.0) {
                     return;  // soft pmin: a priced slack, never infeasible
                   }
                   const auto hi =
                       upper_of(gs.pmax, gs.capacity, st, t, b, cls, "pmax");
                   if (hi.value) {
                     pair_check(elem,
                                std::format("Generator.pmin > {}", hi.name),
                                st,
                                b,
                                "Generator.pmin",
                                *pmin,
                                gs.pmin.source,
                                hi.name,
                                *hi.value,
                                hi.source);
                   }
                 });
    }
  }

  [[nodiscard]] std::optional<std::size_t> find_generator(
      const SingleId& id) const
  {
    const auto& gens = m_system_->generator_array;
    for (std::size_t i = 0; i < gens.size(); ++i) {
      if (const auto* u = std::get_if<Uid>(&id)) {
        if (gens[i].uid == *u) {
          return i;
        }
      } else if (const auto* n = std::get_if<Name>(&id);
                 n != nullptr && gens[i].name == *n)
      {
        return i;
      }
    }
    return std::nullopt;
  }

  void check_commitments()
  {
    const auto& stages = m_res_->stages();
    for (const auto& c : slice(m_system_->commitment_array)) {
      if (!c.targets_generator()) {
        continue;
      }
      const auto gi = find_generator(c.generator);
      if (!gi || *gi >= m_gens_->size()) {
        continue;
      }
      constexpr std::string_view cls = Commitment::class_name.full_name();
      const auto& gs = (*m_gens_)[*gi];
      // Hydro units legitimately carry Generator.pmin (e.g. a minimum
      // downstream flow); only thermal units get the hidden must-run
      // warning.
      const bool hydro =
          std::ranges::any_of(m_system_->turbine_array,
                              [&](const Turbine& tb)
                              { return find_generator(tb.generator) == gi; });
      const auto active = m_res_->resolve(cls, c.uid, c.active);
      const auto cpmin = m_res_->resolve(cls, c.uid, c.pmin);
      const auto fixed = m_res_->resolve(cls, c.uid, c.fixed_status);
      const auto ramp_up = m_res_->resolve(cls, c.uid, c.ramp_up);
      const auto ramp_down = m_res_->resolve(cls, c.uid, c.ramp_down);
      const bool must_run = c.must_run.value_or(false);
      const auto elem = label(cls, c);
      const auto& gname = m_system_->generator_array[*gi].name;
      constexpr std::string_view gen_cls = Generator::class_name.full_name();

      const auto forced_on =
          [&](const StageInfo& st, std::size_t t, std::size_t b) -> bool
      {
        if (const auto pin = fixed.at(st, t, b); pin && *pin >= 0.0) {
          if (*pin <= 1.0) {
            return *pin >= 0.5;
          }
        }
        return must_run;
      };
      const auto status_src =
          [&](const StageInfo& st, std::size_t t, std::size_t b)
      {
        const auto pin = fixed.at(st, t, b);
        return (pin && *pin >= 0.5 && *pin <= 1.0)
            ? std::format("fixed_status {}", fixed.source)
            : std::string {"must_run"};
      };

      for_blocks(
          active,
          [&](const StageInfo& st, std::size_t t, std::size_t b)
          {
            if (!bounds_active_at(gs.active, st, t)) {
              return;
            }
            // Generator.pmin is the unconditional column bound: with
            // gen <= Pmax·u it forces u = 1 (a hidden must-run).
            const auto gpmin = gs.pmin.at(st, t, b);
            if (!hydro && gpmin && *gpmin > 0.0
                && gs.pmin_fcost.at(st, t, b).value_or(0.0) <= 0.0)
            {
              const auto pin = fixed.at(st, t, b);
              const bool fixed_off = pin && *pin >= 0.0 && *pin < 0.5;
              m_out_.add(
                  /*inversion=*/fixed_off,
                  elem,
                  fixed_off
                      ? "Generator.pmin > 0 while the commitment is fixed off"
                      : "Generator.pmin forces the unit on (hidden must-run); "
                        "use Commitment.pmin for a conditional minimum",
                  *gpmin,
                  [&]
                  {
                    return std::format(
                        "Generator.pmin {} [{}] of '{}' > 0 at {}{}",
                        *gpmin,
                        gs.pmin.source,
                        gname,
                        where(st, b),
                        fixed_off ? std::format(" with Commitment.fixed_status "
                                                "{} [{}]",
                                                pin.value_or(0.0),
                                                fixed.source)
                                  : std::string {});
                  });
            }
            const auto hi =
                upper_of(gs.pmax, gs.capacity, st, t, b, gen_cls, "pmax");
            if (!hi.value) {
              return;
            }
            const bool on = forced_on(st, t, b);
            const auto floor = cpmin.at(st, t, b);
            if (floor && *floor > 0.0 && exceeds(*floor, *hi.value)) {
              m_out_.add(
                  on,
                  elem,
                  on ? "Commitment.pmin > effective Generator pmax (forced on)"
                     : "Commitment.pmin > effective Generator pmax (unit "
                       "cannot start)",
                  *floor - *hi.value,
                  [&]
                  {
                    return std::format(
                        "Commitment.pmin {} [{}] > effective Generator pmax {} "
                        "of '{}' ({} [{}]) at {}{}",
                        *floor,
                        cpmin.source,
                        *hi.value,
                        gname,
                        hi.name,
                        hi.source,
                        where(st, b),
                        on ? std::format(" while forced on ({})",
                                         status_src(st, t, b))
                           : std::string {});
                  });
            } else if (on && *hi.value <= 0.0) {
              m_out_.add(/*inversion=*/false,
                         elem,
                         "forced on with Generator pmax = 0",
                         0.0,
                         [&]
                         {
                           return std::format(
                               "forced on ({}) while the effective Generator "
                               "pmax of '{}' is 0 ({} [{}]) at {}",
                               status_src(st, t, b),
                               gname,
                               hi.name,
                               hi.source,
                               where(st, b));
                         });
            }
          });

      if (stages.empty() || stages.front().block_uids.empty()
          || !bounds_active_at(active, stages.front(), 0))
      {
        continue;
      }
      check_initial_state(c, gs, elem, cpmin, ramp_up, ramp_down, forced_on);
    }
  }

  template<typename ForcedOn>
  void check_initial_state(const Commitment& c,
                           const GenScheds& gs,
                           const std::string& elem,
                           const Sched& cpmin,
                           const Sched& ramp_up,
                           const Sched& ramp_down,
                           const ForcedOn& forced_on)
  {
    const auto& st = m_res_->stages().front();
    constexpr std::size_t t = 0;
    constexpr std::size_t b = 0;
    const bool on0 = forced_on(st, t, b);
    const double dur0 = st.durations.front();
    const auto hi = upper_of(gs.pmax,
                             gs.capacity,
                             st,
                             t,
                             b,
                             Generator::class_name.full_name(),
                             "pmax");

    if (c.initial_power) {
      const double ip = *c.initial_power;
      if (ip < -1e-6) {
        m_out_.add(/*inversion=*/true,
                   elem,
                   "Commitment.initial_power < 0",
                   -ip,
                   [&]
                   {
                     return std::format(
                         "Commitment.initial_power {} is negative", ip);
                   });
      } else if (hi.value && exceeds(ip, *hi.value)) {
        // initial_p − p[0] ≤ RD·u[0]: a forced-on unit cannot come down
        // below initial_power − ramp_down·duration in block 1.
        const auto rd = ramp_down.at(st, t, b);
        const bool unreachable = on0 && st.chronological && rd
            && exceeds(ip - (*rd * dur0), *hi.value);
        m_out_.add(
            unreachable,
            elem,
            unreachable
                ? "Commitment.initial_power above effective Generator pmax "
                  "beyond Commitment.ramp_down"
                : "Commitment.initial_power above effective Generator pmax",
            ip - *hi.value,
            [&]
            {
              return std::format(
                  "Commitment.initial_power {} > effective Generator pmax {} "
                  "({} [{}]) at {}{}",
                  ip,
                  *hi.value,
                  hi.name,
                  hi.source,
                  where(st, b),
                  unreachable
                      ? std::format(" (Commitment.ramp_down {} [{}] over {} h, "
                                    "forced on)",
                                    rd.value_or(0.0),
                                    ramp_down.source,
                                    dur0)
                      : std::string {});
            });
      }
    }

    // Hot start with a ramp limit: the block-1 floor must be reachable
    // from initial_power within ramp_up · duration.
    if (c.initial_status.value_or(0.0) < 0.5 || !st.chronological) {
      return;
    }
    const auto ru = ramp_up.at(st, t, b);
    if (!ru) {
      return;
    }
    double floor = 0.0;
    if (gs.pmin_fcost.at(st, t, b).value_or(0.0) <= 0.0) {
      floor = std::max(0.0, gs.pmin.at(st, t, b).value_or(0.0));
    }
    if (on0) {
      floor = std::max(floor, cpmin.at(st, t, b).value_or(0.0));
    }
    const double ip = c.initial_power.value_or(0.0);
    const double reach = ip + (*ru * dur0);
    if (floor > 0.0 && exceeds(floor, reach)) {
      m_out_.add(/*inversion=*/false,
                 elem,
                 "block-1 floor out of Commitment.ramp_up reach",
                 floor - reach,
                 [&]
                 {
                   return std::format(
                       "block-1 floor {} > Commitment.initial_power {} + "
                       "Commitment.ramp_up {} "
                       "[{}] x {} h at {}",
                       floor,
                       ip,
                       *ru,
                       ramp_up.source,
                       dur0,
                       where(st, b));
                 });
    }
  }

  void check_demands()
  {
    for (const auto& d : slice(m_system_->demand_array)) {
      constexpr std::string_view cls = Demand::class_name.full_name();
      const auto lmin = m_res_->resolve(cls, d.uid, d.lmin);
      if (!lmin.given()) {
        continue;
      }
      const auto active = m_res_->resolve(cls, d.uid, d.active);
      const auto lmax = m_res_->resolve(cls, d.uid, d.lmax);
      const auto cap = fixed_capacity(d)
          ? m_res_->resolve(cls, d.uid, d.capacity)
          : Sched {};
      const auto elem = label(cls, d);
      for_blocks(active,
                 [&](const StageInfo& st, std::size_t t, std::size_t b)
                 {
                   const auto lo = lmin.at(st, t, b);
                   const auto hi = upper_of(lmax, cap, st, t, b, cls, "lmax");
                   // A zero-lmax block serves nothing whatever lmin says.
                   if (lo && hi.value && *hi.value > 0.0) {
                     pair_check(elem,
                                std::format("Demand.lmin > {}", hi.name),
                                st,
                                b,
                                "Demand.lmin",
                                *lo,
                                lmin.source,
                                hi.name,
                                *hi.value,
                                hi.source);
                   }
                 });
    }
  }

  void check_lines()
  {
    for (const auto& l : slice(m_system_->line_array)) {
      constexpr std::string_view cls = Line::class_name.full_name();
      const auto active = m_res_->resolve(cls, l.uid, l.active);
      const auto in_service = m_res_->resolve(cls, l.uid, l.in_service);
      const auto tab = m_res_->resolve(cls, l.uid, l.tmax_ab);
      const auto tba = m_res_->resolve(cls, l.uid, l.tmax_ba);
      // signed (min, max) pairs: B→A side as a signed lower bound
      const std::array pairs {
          std::pair {m_res_->resolve(cls, l.uid, l.min_flow),
                     m_res_->resolve(cls, l.uid, l.max_flow)},
          std::pair {m_res_->resolve(cls, l.uid, l.min_rating),
                     m_res_->resolve(cls, l.uid, l.max_rating)},
          std::pair {m_res_->resolve(cls, l.uid, l.overload_min_rating),
                     m_res_->resolve(cls, l.uid, l.overload_max_rating)},
          std::pair {m_res_->resolve(cls, l.uid, l.outage_min_rating),
                     m_res_->resolve(cls, l.uid, l.outage_max_rating)},
      };
      constexpr std::array<std::string_view, 4> names {
          "flow", "rating", "overload_rating", "outage_rating"};
      const bool any = tab.given() || tba.given()
          || std::ranges::any_of(
                           pairs,
                           [](const auto& p)
                           { return p.first.given() && p.second.given(); });
      if (!any) {
        continue;
      }
      const auto elem = label(cls, l);
      for_blocks(
          active,
          [&](const StageInfo& st, std::size_t t, std::size_t b)
          {
            if (const auto on = in_service.at(st, t, b); on && *on == 0.0) {
              return;  // open circuit: no flow column in this block
            }
            // Flow in [-tmax_ba, tmax_ab]: inverted when -tmax_ba >
            // tmax_ab.
            const auto ab = tab.at(st, t, b);
            const auto ba = tba.at(st, t, b);
            if (ab && ba) {
              pair_check(elem,
                         "-Line.tmax_ba > Line.tmax_ab",
                         st,
                         b,
                         "-Line.tmax_ba",
                         -*ba,
                         tba.source,
                         "Line.tmax_ab",
                         *ab,
                         tab.source);
            }
            for (std::size_t k = 0; k < pairs.size(); ++k) {
              const auto lo = pairs[k].first.at(st, t, b);
              const auto hi = pairs[k].second.at(st, t, b);
              if (lo && hi) {
                pair_check(elem,
                           std::format("Line.min_{0} > Line.max_{0}", names[k]),
                           st,
                           b,
                           std::format("Line.min_{}", names[k]),
                           *lo,
                           pairs[k].first.source,
                           std::format("Line.max_{}", names[k]),
                           *hi,
                           pairs[k].second.source);
              }
            }
          });
    }
  }

  /// emin / emax / eini / efin of a Reservoir or Battery.
  template<typename S>
  void check_storage(std::string_view cls, const S& s)
  {
    const auto active = m_res_->resolve(cls, s.uid, s.active);
    const auto emin = m_res_->resolve(cls, s.uid, s.emin);
    const auto emax = m_res_->resolve(cls, s.uid, s.emax);
    Sched cap;
    if constexpr (requires { s.expcap; }) {
      if (fixed_capacity(s)) {
        cap = m_res_->resolve(cls, s.uid, s.capacity);
      }
    } else {
      cap = m_res_->resolve(cls, s.uid, s.capacity);
    }
    const auto elem = label(cls, s);
    if (emin.given()) {
      for_blocks(active,
                 [&](const StageInfo& st, std::size_t t, std::size_t b)
                 {
                   const auto lo = emin.at(st, t, b);
                   const auto hi = upper_of(emax, cap, st, t, b, cls, "emax");
                   if (lo && hi.value) {
                     pair_check(elem,
                                std::format("{}.emin > {}", cls, hi.name),
                                st,
                                b,
                                std::format("{}.emin", cls),
                                *lo,
                                emin.source,
                                hi.name,
                                *hi.value,
                                hi.source);
                   }
                 });
    }
    const auto& stages = m_res_->stages();
    if (stages.empty()) {
      return;
    }
    const auto& first = stages.front();
    const auto& last = stages.back();
    if (s.eini && !first.block_uids.empty()) {
      const auto hi = upper_of(emax, cap, first, 0, 0, cls, "emax");
      if (hi.value) {
        // Not an inversion: the start volume may spill / discharge down
        // to emax within the first block.
        pair_check(elem,
                   std::format("{}.eini > {}", cls, hi.name),
                   first,
                   0,
                   std::format("{}.eini", cls),
                   *s.eini,
                   "scalar",
                   hi.name,
                   *hi.value,
                   hi.source,
                   /*inversion=*/false);
      }
      if (const auto lo = emin.at(first, 0, 0)) {
        pair_check(elem,
                   std::format("{0}.eini < {0}.emin", cls),
                   first,
                   0,
                   std::format("{}.emin", cls),
                   *lo,
                   emin.source,
                   std::format("{}.eini", cls),
                   *s.eini,
                   "scalar",
                   /*inversion=*/false);
      }
    }
    if (s.efin && !last.block_uids.empty()) {
      const auto lb = last.block_uids.size() - 1;
      const auto hi =
          upper_of(emax, cap, last, stages.size() - 1, lb, cls, "emax");
      if (hi.value) {
        // `vol_end >= efin` is hard unless `efin_cost > 0` (soft slack).
        const bool hard = s.efin_cost.value_or(0.0) <= 0.0;
        pair_check(
            elem,
            std::format(
                "{}.efin > {}{}", cls, hi.name, hard ? "" : " (soft efin)"),
            last,
            lb,
            std::format("{}.efin", cls),
            *s.efin,
            "scalar",
            hi.name,
            *hi.value,
            hi.source,
            hard);
      }
    }
  }

  void check_reservoirs()
  {
    for (const auto& r : slice(m_system_->reservoir_array)) {
      constexpr std::string_view cls = Reservoir::class_name.full_name();
      check_storage(cls, r);
      if (r.fmin && r.fmax && exceeds(*r.fmin, *r.fmax)) {
        const auto& stages = m_res_->stages();
        if (!stages.empty()) {
          pair_check(label(cls, r),
                     "Reservoir.fmin > Reservoir.fmax",
                     stages.front(),
                     0,
                     "Reservoir.fmin",
                     *r.fmin,
                     "scalar",
                     "Reservoir.fmax",
                     *r.fmax,
                     "scalar");
        }
      }
    }
  }

  /// Daily / cycle close `efin == eini` of a battery without a state
  /// variable that the stage cannot meet for lack of charging,
  /// on a first-phase stage whose start level is still pinned at
  /// `eini > 0`, with a standing loss > 0.  The charge capability of a
  /// block is `min(pmax_charge, pmax of every co-located charge source)`
  /// (`source_generator`, converter-emitted `<bat>_charge_source` user
  /// constraints; battery_charge_source.hpp).  Two cases:
  ///  - no charging capability on any block of the stage: the stored
  ///    energy can only decay;
  ///  - full start: no charging capability on the trailing m blocks and
  ///    `eini > emax_before · Π_k (1 − loss_h · Δ_k)` — coming back to
  ///    `eini` needs a level above the `emax` of the block before them.
  /// Not reported where the close is relaxed: an explicit `cycle_close`
  /// `le` / `none`, or the `auto_relax_unchargeable_close` rule.  A later
  /// phase starts free and a relaxed earlier stage may end lower, so
  /// neither qualifies.
  void check_battery_close(const Battery& bat)
  {
    constexpr std::string_view cls = Battery::class_name.full_name();
    constexpr std::string_view gen_cls = Generator::class_name.full_name();
    const double eini = bat.eini.value_or(0.0);
    if (eini <= 0.0
        || storage_carries_state(bat, storage_state_defaults::battery))
    {
      return;
    }
    const auto pmax_charge = m_res_->resolve(cls, bat.uid, bat.pmax_charge);
    struct Source
    {
      ChargeSource src;
      Name gen_name;
      Sched active;
      Sched pmax;
    };
    std::vector<Source> sources;
    for (auto& cs : find_charge_sources(*m_system_, bat)) {
      const auto gi = find_generator(SingleId {cs.generator});
      if (!gi) {
        continue;
      }
      const auto& g = m_system_->generator_array[*gi];
      sources.push_back(Source {
          .src = std::move(cs),
          .gen_name = g.name,
          .active = m_res_->resolve(gen_cls, g.uid, g.active),
          .pmax = m_res_->resolve(gen_cls, g.uid, g.pmax),
      });
    }
    if (!pmax_charge.given() && sources.empty()) {
      return;  // no charge limit: the battery can always recharge
    }
    const bool daily =
        bat.daily_cycle.value_or(storage_state_defaults::battery.daily_cycle);
    const auto active = m_res_->resolve(cls, bat.uid, bat.active);
    const auto loss = m_res_->resolve(cls, bat.uid, bat.annual_standing_loss);
    const auto emax = m_res_->resolve(cls, bat.uid, bat.emax);
    const auto cap = fixed_capacity(bat)
        ? m_res_->resolve(cls, bat.uid, bat.capacity)
        : Sched {};
    const auto elem = label(cls, bat);
    const auto& stages = m_res_->stages();

    // Charge capability of block b and the binding term's description.
    const auto capability = [&](const StageInfo& st,
                                std::size_t t,
                                std::size_t b) -> std::pair<double, std::string>
    {
      double c = std::numeric_limits<double>::infinity();
      std::string what;
      if (const auto v = pmax_charge.at(st, t, b)) {
        c = *v;
        what = std::format("Battery.pmax_charge [{}]", pmax_charge.source);
      }
      const auto buid = b < st.block_uids.size() ? st.block_uids[b] : Uid {0};
      for (const auto& s : sources) {
        if (!s.src.covers(make_uid<Block>(buid))) {
          continue;
        }
        const double v = bounds_active_at(s.active, st, t)
            ? s.pmax.at(st, t, b).value_or(
                  std::numeric_limits<double>::infinity())
            : 0.0;
        if (v < c) {
          c = v;
          what = std::format("charge source Generator '{}' pmax [{}]",
                             s.gen_name,
                             s.pmax.source);
        }
      }
      return {c, what};
    };

    bool pinned = false;  // stage start level == eini
    bool prev_active = false;
    for (std::size_t t = 0; t < stages.size(); ++t) {
      const auto& st = stages[t];
      if (!st.first_phase) {
        break;
      }
      if (!bounds_active_at(active, st, t)) {
        prev_active = false;
        continue;
      }
      if (!prev_active) {
        pinned = true;  // (re)activation: the chain starts at eini
      }
      prev_active = true;
      if (daily && (st.cycle_grouped || (m_periodic_storage_ && st.periodic))) {
        pinned = false;  // weighted cycle group / free periodic start
        continue;
      }
      const auto nb = st.block_uids.size();
      // Trailing run of blocks without charging capability.
      std::size_t run = 0;
      std::string run_what;
      while (run < nb) {
        const auto [c, what] = capability(st, t, nb - 1 - run);
        if (c > 0.0) {
          break;
        }
        if (run_what.empty()) {
          run_what = what;
        }
        ++run;
      }
      const auto mode = cycle_close_at(bat.cycle_close, t);
      const auto lv = loss.at(st, t, 0);
      const double loss_v = lv.value_or(m_battery_loss_);
      // Energy-balance time scale (StorageLP `dc_stage_scale`).
      double dur = 0.0;
      for (const auto d : st.durations) {
        dur += d;
      }
      double scale = 1.0;
      if (daily && dur > 0.0) {
        if (st.period_hours) {
          scale = *st.period_hours / dur;
        } else if (dur > 24.0 && nb > 0 && dur / static_cast<double>(nb) > 1.0)
        {
          scale = 24.0 / dur;
        }
      }
      // Infeasible-by-construction test of the equal close.
      bool whole = run == nb && nb > 0;
      std::optional<double> need_emax;  // full start: level needed / emax
      double before_emax = 0.0;
      std::string before_src;
      if (!whole && run > 0 && !st.point_sampling && loss_v > 0.0) {
        double keep = 1.0;
        for (std::size_t k = nb - run; k < nb; ++k) {
          keep *= 1.0 - (loss_v / 8760.0 * st.durations[k] * scale);
        }
        const auto hi = upper_of(emax, cap, st, t, nb - run - 1, cls, "emax");
        if (hi.value && keep > 0.0
            && eini > (*hi.value * keep * (1.0 + 1e-9)) + 1e-9)
        {
          need_emax = eini / keep;
          before_emax = *hi.value;
          before_src = std::format("{} [{}]", hi.name, hi.source);
        }
      }
      const bool infeasible = whole || need_emax.has_value();
      const bool relaxed = !mode && m_auto_relax_close_ && infeasible;
      const auto close =
          mode.value_or(relaxed ? CycleClose::le : CycleClose::equal);
      if (pinned && infeasible && close == CycleClose::equal && loss_v > 0.0) {
        const auto loss_src = lv
            ? std::format("Battery.annual_standing_loss [{}]", loss.source)
            : std::string {
                  "model_options.battery_annual_standing_loss (default)"};
        m_out_.add(
            /*inversion=*/true,
            elem,
            std::format("storage_close efin == eini infeasible at stage {}",
                        st.uid),
            eini,
            [&]
            {
              const auto cause = whole
                  ? std::format(
                        "no charging capability ({} = 0) on all {} "
                        "block(s) of stage {}",
                        run_what,
                        nb,
                        st.uid)
                  : std::format(
                        "full start: no charging capability ({} = 0) on "
                        "the last {} block(s) of stage {}, so ending at "
                        "eini needs {:.6g} before them, above {} {}",
                        run_what,
                        run,
                        st.uid,
                        need_emax.value_or(0.0),
                        before_src,
                        before_emax);
              return std::format(
                  "{}; Battery.eini {} > 0 and {} {} > 0: with "
                  "Battery.cycle_close = equal{} (daily_cycle = {}) the "
                  "stored energy cannot come back; set Battery.cycle_close "
                  "= le for the stage or "
                  "model_options.auto_relax_unchargeable_close = true",
                  cause,
                  eini,
                  loss_src,
                  loss_v,
                  mode ? "" : " (default)",
                  daily);
            });
      }
      if (close != CycleClose::equal) {
        pinned = false;  // may end below eini: the next start is lower
      }
    }
  }

  void check_batteries()
  {
    for (const auto& bat : slice(m_system_->battery_array)) {
      constexpr std::string_view cls = Battery::class_name.full_name();
      check_storage(cls, bat);
      check_battery_close(bat);
      const auto active = m_res_->resolve(cls, bat.uid, bat.active);
      const std::array pairs {
          std::pair {m_res_->resolve(cls, bat.uid, bat.pmin_charge),
                     m_res_->resolve(cls, bat.uid, bat.pmax_charge)},
          std::pair {m_res_->resolve(cls, bat.uid, bat.pmin_discharge),
                     m_res_->resolve(cls, bat.uid, bat.pmax_discharge)},
      };
      constexpr std::array<std::string_view, 2> names {"charge", "discharge"};
      if (std::ranges::none_of(pairs,
                               [](const auto& p) { return p.first.given(); }))
      {
        continue;
      }
      const auto elem = label(cls, bat);
      for_blocks(active,
                 [&](const StageInfo& st, std::size_t t, std::size_t b)
                 {
                   for (std::size_t k = 0; k < pairs.size(); ++k) {
                     const auto lo = pairs[k].first.at(st, t, b);
                     const auto hi = pairs[k].second.at(st, t, b);
                     if (lo && hi && *lo > 0.0) {
                       pair_check(
                           elem,
                           std::format("Battery.pmin_{0} > Battery.pmax_{0}",
                                       names[k]),
                           st,
                           b,
                           std::format("Battery.pmin_{}", names[k]),
                           *lo,
                           pairs[k].first.source,
                           std::format("Battery.pmax_{}", names[k]),
                           *hi,
                           pairs[k].second.source);
                     }
                   }
                 });
    }
  }

  void check_waterways()
  {
    for (const auto& w : slice(m_system_->waterway_array)) {
      constexpr std::string_view cls = Waterway::class_name.full_name();
      const auto fmin = m_res_->resolve(cls, w.uid, w.fmin);
      if (!fmin.given()) {
        continue;
      }
      const auto active = m_res_->resolve(cls, w.uid, w.active);
      const auto fmax = m_res_->resolve(cls, w.uid, w.fmax);
      const auto cap = m_res_->resolve(cls, w.uid, w.capacity);
      const auto fcost = m_res_->resolve(cls, w.uid, w.fmin_fcost);
      const auto elem = label(cls, w);
      for_blocks(
          active,
          [&](const StageInfo& st, std::size_t t, std::size_t b)
          {
            const auto lo = fmin.at(st, t, b);
            if (!lo || *lo <= 0.0 || fcost.at(st, t, b).value_or(0.0) > 0.0) {
              return;  // no floor, or a soft (priced) floor
            }
            const auto hi = upper_of(fmax, cap, st, t, b, cls, "fmax");
            if (hi.value) {
              pair_check(elem,
                         std::format("Waterway.fmin > {}", hi.name),
                         st,
                         b,
                         "Waterway.fmin",
                         *lo,
                         fmin.source,
                         hi.name,
                         *hi.value,
                         hi.source);
            }
          });
    }
  }

  void check_reserve_provisions()
  {
    for (const auto& rp : slice(m_system_->reserve_provision_array)) {
      constexpr std::string_view cls = ReserveProvision::class_name.full_name();
      const std::array pairs {
          std::pair {m_res_->resolve(cls, rp.uid, rp.urmin),
                     m_res_->resolve(cls, rp.uid, rp.urmax)},
          std::pair {m_res_->resolve(cls, rp.uid, rp.drmin),
                     m_res_->resolve(cls, rp.uid, rp.drmax)},
      };
      constexpr std::array<std::string_view, 2> names {"ur", "dr"};
      if (std::ranges::none_of(pairs,
                               [](const auto& p) { return p.first.given(); }))
      {
        continue;
      }
      const auto active = m_res_->resolve(cls, rp.uid, rp.active);
      const auto elem = label(cls, rp);
      for_blocks(
          active,
          [&](const StageInfo& st, std::size_t t, std::size_t b)
          {
            for (std::size_t k = 0; k < pairs.size(); ++k) {
              const auto lo = pairs[k].first.at(st, t, b);
              const auto hi = pairs[k].second.at(st, t, b);
              if (lo && hi && *lo > 0.0) {
                pair_check(
                    elem,
                    std::format(
                        "ReserveProvision.{0}min > ReserveProvision.{0}max",
                        names[k]),
                    st,
                    b,
                    std::format("ReserveProvision.{}min", names[k]),
                    *lo,
                    pairs[k].first.source,
                    std::format("ReserveProvision.{}max", names[k]),
                    *hi,
                    pairs[k].second.source);
              }
            }
          });
    }
  }

  const System* m_system_;
  Resolver* m_res_;
  const std::vector<GenScheds>* m_gens_;
  std::size_t m_begin_ {0};
  std::size_t m_end_ {0};
  bool m_auto_relax_close_ {false};
  bool m_periodic_storage_ {false};
  double m_battery_loss_ {0.0};
  Findings m_out_ {};
};

[[nodiscard]] std::string describe(const BoundFinding& f)
{
  return std::format(
      "{}: {} — {}{}",
      f.element,
      f.check,
      f.text,
      f.blocks > 1
          ? std::format(
                " ({} block(s) in total, largest gap {:.6g})", f.blocks, f.gap)
          : std::string {});
}

}  // namespace

std::size_t check_bound_consistency(ValidationResult& result,
                                    const Planning& planning)
{
  return check_bound_consistency(
      result,
      planning,
      planning.options.sanity_options.effective_validation_threads());
}

std::size_t check_bound_consistency(ValidationResult& result,
                                    const Planning& planning,
                                    int threads,
                                    std::size_t min_parallel_size)
{
  const auto& sopts = planning.options.sanity_options;
  const auto mode = sopts.effective_bound_check();
  if (mode == BoundCheckMode::off) {
    return 0;
  }
  const auto start = std::chrono::steady_clock::now();
  const auto& sys = planning.system;
  Resolver res(planning);
  ValidationExecutor exec(threads,
                          planning_work_size(planning) >= min_parallel_size,
                          "Bound check pool");

  // Generator schedules first (the commitment scan reads them).
  std::vector<GenScheds> gens(sys.generator_array.size());
  const auto chunk_of = [&](std::size_t n)
  {
    // serial: one scan per class, exactly the historical loop
    if (!exec.parallel()) {
      return std::max<std::size_t>(n, 1);
    }
    const auto parts = static_cast<std::size_t>(exec.threads()) * 4;
    return std::max<std::size_t>((n + parts - 1) / parts, 8);
  };
  {
    const auto chunk = chunk_of(gens.size());
    const auto nchunks = (gens.size() + chunk - 1) / chunk;
    exec.for_each_index(
        nchunks,
        [&](std::size_t c)
        {
          const auto last = std::min(gens.size(), (c + 1) * chunk);
          for (auto i = c * chunk; i < last; ++i) {
            gens[i] = resolve_gen_scheds(res, sys.generator_array[i]);
          }
        });
  }

  // One scan per (class, element range), merged in that order.
  struct Scan
  {
    BoundClass cls {};
    std::size_t begin {0};
    std::size_t end {0};
    Findings out {};
  };
  std::vector<Scan> scans;
  {
    const BoundChecker sizer(planning, res, gens);
    for (const auto cls : kBoundClasses) {
      const auto n = sizer.class_size(cls);
      const auto chunk = chunk_of(n);
      for (std::size_t b = 0; b < n; b += chunk) {
        scans.push_back(Scan {
            .cls = cls,
            .begin = b,
            .end = std::min(n, b + chunk),
        });
      }
    }
  }
  exec.for_each_index(scans.size(),
                      [&](std::size_t k)
                      {
                        auto& scan = scans[k];
                        BoundChecker checker(planning, res, gens);
                        checker.run(scan.cls, scan.begin, scan.end);
                        scan.out = checker.findings();
                      });
  Findings merged;
  for (const auto& scan : scans) {
    merged.merge(scan.out);
  }
  const auto& items = merged.items();

  const auto max_lines = static_cast<std::size_t>(
      std::max<Int>(sopts.effective_bound_check_max_lines(), 0));
  const auto max_named = static_cast<std::size_t>(
      std::max<Int>(sopts.effective_max_offenders(), 0));
  const bool strict = mode == BoundCheckMode::strict;
  auto& inv_out = strict ? result.errors : result.warnings;

  std::size_t inversions = 0;
  // suspect category → (count, first names)
  std::map<std::string, std::pair<std::size_t, std::vector<std::string>>>
      suspects;
  for (const auto& f : items) {
    SPDLOG_DEBUG("Bound check: {}", describe(f));
    if (f.inversion) {
      if (inversions < max_lines) {
        inv_out.push_back(std::format("Bound check: {}", describe(f)));
      }
      ++inversions;
    } else {
      auto& [count, names] = suspects[f.check];
      ++count;
      if (names.size() < max_named) {
        names.push_back(describe(f));
      }
    }
  }
  if (inversions > max_lines) {
    inv_out.push_back(std::format(
        "Bound check: {} more inversion(s) not listed (raise "
        "sanity_options.bound_check_max_lines, or see the debug log)",
        inversions - max_lines));
  }
  if (inversions > 0) {
    inv_out.push_back(std::format(
        "Bound check: {} element bound inversion(s) make the LP infeasible "
        "by construction{}",
        inversions,
        strict ? "; fix the data, or set sanity_options.bound_check = warn "
                 "(or off) to build the LP anyway"
               : ""));
  }
  for (const auto& [check, entry] : suspects) {
    const auto& [count, names] = entry;
    std::string top;
    for (const auto& n : names) {
      top += top.empty() ? n : "; " + n;
    }
    result.warnings.push_back(std::format(
        "Bound check: {} element(s) with {}: {}{}",
        count,
        check,
        top,
        count > names.size() ? std::format(" (+{} more)", count - names.size())
                             : std::string {}));
  }

  const std::chrono::duration<double> secs =
      std::chrono::steady_clock::now() - start;
  SPDLOG_INFO(
      "Bound check ({}): {} inversion(s), {} warning category(ies), {} "
      "input table(s) read, {:.2f} s ({} thread(s))",
      enum_name(mode),
      inversions,
      suspects.size(),
      res.tables_read(),
      secs.count(),
      exec.threads());
  return inversions;
}

}  // namespace gtopt
