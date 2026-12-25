// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      operation_table.hpp
 * @brief     Operation tables: values set between stages from the state
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An `OperationTable` turns the stage-start state (reservoir volumes,
 * VolumeRight balances, the previous stage's solved flows) and the
 * stage's own inflows into plain numbers, as PLP does in `FijaMaule` /
 * `FijaLajaM` before every solve.  The LP only receives bounds,
 * right-hand sides and stage-start balances from it, so a table never
 * adds a column or a row.
 *
 * Expression grammar (the same as the Python reference evaluator,
 * `scripts/gtopt_expand/operation_table.py`), loosest first:
 *
 *   or | and | not | < <= > >= == != (no chaining) | + - | * / | unary -
 *
 * with numbers, names, `table.output` and the functions `min`, `max`,
 * `abs`, `clamp(x, low, high)` and `if(condition, then, else)`.
 * Conditions are 0 / 1; `if`, `and` and `or` evaluate only what they need.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/// Values by name: `output` inside a table, `table.output` outside it.
using OperationValues = std::map<std::string, double, std::less<>>;

/// One compiled expression.
class OperationExpr
{
public:
  /// Deepest nesting accepted by `parse`.
  static constexpr int max_depth = 64;

  /// Value of a name, or nullopt when it is unknown.
  using Lookup = std::function<std::optional<double>(std::string_view)>;

  [[nodiscard]] static std::expected<OperationExpr, std::string> parse(
      std::string_view text);

  /// The value, or the reason why it is undefined (unknown name, division
  /// by zero, non-finite result).
  [[nodiscard]] std::expected<double, std::string> evaluate(
      const Lookup& lookup) const;

  /// Every name the expression refers to, in order of appearance.
  [[nodiscard]] std::vector<std::string_view> names() const;

private:
  friend class OperationExprParser;

  enum class Op : std::uint8_t
  {
    number,
    name,
    negate,
    logical_not,
    logical_and,
    logical_or,
    add,
    subtract,
    multiply,
    divide,
    less,
    less_equal,
    greater,
    greater_equal,
    equal,
    not_equal,
    minimum,
    maximum,
    absolute,
    clamp,
    conditional,
  };

  struct Node
  {
    Op op {Op::number};
    double number {0.0};
    std::string name {};
    std::vector<std::size_t> args {};  ///< Positions in `m_nodes_`
  };

  [[nodiscard]] std::expected<double, std::string> eval_node(
      std::size_t index, const Lookup& lookup) const;

  std::vector<Node> m_nodes_ {};
  std::size_t m_root_ {0};
};

/// Seepage line active from `volume` upwards: `constant + slope * V`.
struct OperationSeepageSegment
{
  Real volume {0.0};  ///< Lower volume of the segment [hm³]
  Real slope {0.0};  ///< [m³/s per hm³]
  Real constant {0.0};  ///< [m³/s]
};

/// One table input.  Exactly one of `volume`, `seepage`, `inflow`,
/// `right_in`, `prev_sol` and `prev` is set.
struct OperationInput
{
  Name name {};  ///< Name used by the expressions
  OptName volume {};  ///< Reservoir: its stage-start volume [hm³]
  OptName seepage {};  ///< Reservoir: `segments` at its stage-start volume
  std::vector<OperationSeepageSegment> segments {};
  std::vector<Name> inflow {};  ///< Flows: summed stage-mean inflow [m³/s]
  /// VolumeRight: the balance the previous stage left [hm³], also in a stage
  /// that renews the right.
  OptName right_in {};
  OptName prev_sol {};  ///< Solved value of the previous stage
  OptName aggregate {};  ///< `prev_sol`: "mean" (default) or "volume" [hm³]
  OptName prev {};  ///< Output of this table in the previous stage
  OptReal initial {};  ///< `prev` in the first stage of the horizon
};

struct OperationOutput
{
  Name name {};
  std::string expr {};
};

using OperationParams = std::map<std::string, Real, std::less<>>;
using OperationStageValues =
    std::map<std::string, std::vector<Real>, std::less<>>;

struct OperationTable
{
  Uid uid {unknown_uid};
  Name name {};
  OperationParams params {};
  /// Values by stage position in the horizon.
  OperationStageValues per_stage {};
  std::vector<OperationInput> inputs {};
  std::vector<OperationOutput> outputs {};  ///< Evaluated in order
};

/// PLP `FFiltracionesi`: the line of the last segment with V0 <= volume.
[[nodiscard]] double operation_seepage(
    std::span<const OperationSeepageSegment> segments, double volume) noexcept;

/// Stage data every table can read by name.
struct OperationStage
{
  std::size_t index {0};  ///< Stage position in the horizon
  int month {0};  ///< Calendar month, 1-12
  bool first_stage {false};
  /// The stage opens a calendar month; false in the first stage, where PLP
  /// never resets.
  bool month_start {false};
  double hours {0.0};
  double prev_hours {0.0};  ///< 0 in the first stage
};

/// The compiled tables of a system.  A table reads the outputs of the
/// tables before it.
class OperationTableSet
{
public:
  /// Resolves every input except `seepage` and `prev`.
  using ReadState = std::function<double(const OperationInput&)>;

  OperationTableSet() = default;

  /// @throws std::invalid_argument on a bad expression, an unknown or
  ///         repeated name, or an input without exactly one source; the
  ///         message names the table and the output or input.
  explicit OperationTableSet(std::vector<OperationTable> tables);

  [[nodiscard]] bool empty() const noexcept { return m_tables_.empty(); }

  [[nodiscard]] std::span<const OperationTable> tables() const noexcept
  {
    return m_tables_;
  }

  /// Whether @p key is a `table.output` of the set.
  [[nodiscard]] bool has_output(std::string_view key) const;

  /// Every output of one (scenario, stage), keyed `table.output`.
  ///
  /// @param previous the previous stage's FORWARD outputs; nullptr only in
  ///        the first stage of the horizon, where `prev` takes `initial`
  /// @throws std::runtime_error when a value is undefined; the message
  ///         names the table, the output and the stage
  [[nodiscard]] OperationValues evaluate(const OperationStage& stage,
                                         const ReadState& read_state,
                                         const OperationValues* previous) const;

private:
  std::vector<OperationTable> m_tables_ {};
  std::vector<std::vector<OperationExpr>> m_exprs_ {};
};

/// Whether some input reads the solution of the previous stage
/// (`prev_sol`): it resolves the columns through the AMPL variable
/// registry, which is off by default in a case without user constraints.
[[nodiscard]] inline bool reads_previous_solution(
    std::span<const OperationTable> tables) noexcept
{
  return std::ranges::any_of(tables,
                             [](const OperationTable& table)
                             {
                               return std::ranges::any_of(
                                   table.inputs,
                                   [](const OperationInput& input)
                                   { return input.prev_sol.has_value(); });
                             });
}

}  // namespace gtopt
