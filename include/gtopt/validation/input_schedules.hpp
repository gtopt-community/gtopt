// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      input_schedules.hpp
 * @brief     Field schedules resolved for the load-time input checks
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The bound check and the value checks look at the same field schedules:
 * a scalar, an inline array or an input table.  `Resolver` reads each
 * table once and serves both:
 *
 *  - `resolve` gives the value per (stage, block) (`Sched::at`);
 *  - `extrema` gives only the lowest and highest value of a field, which
 *    is enough to find a wrong sign or a wrong unit.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/arrow_types.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/input_options.hpp>

namespace gtopt
{
struct Planning;
}  // namespace gtopt

namespace gtopt::input_sched
{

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

/// Lowest and highest value of a field.
struct Extrema
{
  double min {0.0};
  double max {0.0};

  constexpr void add(double v) noexcept
  {
    min = v < min ? v : min;
    max = v > max ? v : max;
  }
};

/// One long-layout input table: uid → (stage, block) key → value.
struct BoundTable
{
  /// Rows, lowest and highest value of one uid (NaN values not counted).
  struct Range
  {
    Extrema ext {};
    std::size_t rows {0};
  };

  bool has_stage {false};
  bool has_block {false};
  /// `cells` was filled (an extrema-only read leaves it empty).
  bool indexed {false};
  /// Two rows with the same (uid, stage, block): a table with several
  /// scenarios, read by a field that has none.  `cells` is not usable.
  bool ambiguous {false};
  std::size_t scenarios {1};  ///< distinct values of the scenario column
  std::unordered_map<Uid, std::unordered_map<std::uint64_t, double>> cells {};
  std::unordered_map<Uid, Range> ranges {};
};

/// Index a long-layout table; `nullopt` when it has another layout or a
/// column that is not numeric.  As the reader of a (stage, block) field, it
/// ignores a `scenario` column: one scenario is read, several give two
/// rows for one cell (`ambiguous`).  @p with_cells false: extrema only.
[[nodiscard]] std::optional<BoundTable> index_table(const ArrowTable& table,
                                                    bool with_cells = true);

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
                                         std::size_t b) const;
};

/// Resolves the field schedules of the elements against the simulation
/// and the input directory.  Thread-safe: each table is read once.
class Resolver
{
public:
  explicit Resolver(const Planning& planning);

  [[nodiscard]] const std::vector<StageInfo>& stages() const noexcept
  {
    return m_stages_;
  }

  [[nodiscard]] std::size_t tables_read() const;

  /// The tables that could not be used, `Class/field (reason)`, sorted.
  [[nodiscard]] std::vector<std::string> unusable_tables() const;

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

  /// Lowest and highest value of the field @p fs (any schedule variant)
  /// of element @p uid; `nullopt` when it is empty or its table cannot be
  /// read.  A cell that a table leaves out counts as 0.
  template<typename Field>
  [[nodiscard]] std::optional<Extrema> extrema(std::string_view owner_class,
                                               Uid uid,
                                               const Field& fs)
  {
    std::optional<Extrema> ext;
    std::visit([&](const auto& val) { widen(ext, owner_class, uid, val); }, fs);
    return ext;
  }

  /// `extrema` of an optional field (`nullopt` when unset).
  template<typename Field>
  [[nodiscard]] std::optional<Extrema> extrema(std::string_view owner_class,
                                               Uid uid,
                                               const std::optional<Field>& fs)
  {
    return fs ? extrema(owner_class, uid, *fs) : std::nullopt;
  }

private:
  /// One input table; `full` is the read with cells, `range` the read of
  /// the extrema alone (only when `full` was not needed).
  struct TableEntry
  {
    std::once_flag full_once;
    std::once_flag range_once;
    std::optional<BoundTable> full {};
    std::optional<BoundTable> range {};
    std::atomic<bool> full_done {false};
    std::mutex problem_mutex;
    std::string problem {};  ///< why the table is not usable
  };

  /// Widen @p ext with a number, a table or a (nested) array.
  template<typename Value>
  void widen(std::optional<Extrema>& ext,
             std::string_view owner_class,
             Uid uid,
             const Value& val)
  {
    if constexpr (std::is_same_v<Value, FileSched>) {
      ext = file_extrema(owner_class, uid, val);
    } else if constexpr (std::is_arithmetic_v<Value>) {
      const auto v = static_cast<double>(val);
      if (ext) {
        ext->add(v);
      } else {
        ext = Extrema {
            .min = v,
            .max = v,
        };
      }
    } else {
      for (const auto& sub : val) {
        widen(ext, owner_class, uid, sub);
      }
    }
  }

  void resolve_file(Sched& out,
                    std::string_view owner_class,
                    Uid uid,
                    const FileSched& fsched);

  [[nodiscard]] std::optional<Extrema> file_extrema(
      std::string_view owner_class, Uid uid, const FileSched& fsched);

  /// The entry of @p label (`Class/field`), created on first use.
  [[nodiscard]] TableEntry& entry_of(const std::string& label);

  [[nodiscard]] std::optional<BoundTable> load(TableEntry& entry,
                                               const std::string& path,
                                               bool with_cells) const;

  std::string m_input_dir_ {};
  bool m_parquet_first_ {true};
  InputOptions m_input_options_ {};
  std::optional<std::uint64_t> m_max_bytes_ {};
  std::vector<StageInfo> m_stages_ {};
  std::size_t m_num_blocks_ {0};  ///< blocks of the active stages
  mutable std::mutex m_tables_mutex_ {};
  std::map<std::string, std::unique_ptr<TableEntry>> m_tables_ {};
};

}  // namespace gtopt::input_sched
