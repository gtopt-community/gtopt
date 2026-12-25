// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      operation_runner.hpp
 * @brief     Applies the operation tables of a system to its LP
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One runner per (scene, phase) LP.  It evaluates the `OperationTable`s
 * and writes the results into fixed columns, one coefficient per ledger
 * and the bounds of the user constraints that read
 * `operation_table('name').output`; it never adds a row or a column.
 *
 *  - at LP build, from the initial state;
 *  - in every forward visit (`SystemLP::update_lp`), from the propagated
 *    stage-start state and the previous stage's outputs;
 *  - per SDDP aperture / sampled realization (`apply_inflows`), the same
 *    state with the inflow pinned in that LP.  Only FlowRight bounds and
 *    user constraint rows move here: a ledger start may not depend on the
 * stage's own inflow, which the constructor checks.
 *
 * `prev_sol` inputs read the solution of the previous stage, recorded by
 * `capture_solution` after its forward solve.
 *
 * It keeps column and row indices only, so it survives the collection
 * eviction of `low_memory = compress`.
 */

#pragma once

#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/block.hpp>
#include <gtopt/operation_table.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/scenario.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/stage.hpp>
#include <gtopt/update_context.hpp>

namespace gtopt
{

class LinearInterface;
class LinearProblem;
class OutputContext;
class ScaledView;
class ScenarioLP;
class StageLP;
struct System;
class SystemContext;
class SystemLP;

class OperationRunner
{
public:
  /// @throws std::invalid_argument on a bad table, an unknown
  ///         `table.output` reference, a source without support, or a
  ///         ledger start that depends on the stage's own inflow
  explicit OperationRunner(const System& system);

  /// Record the cell's columns and apply the initial-state values to @p lp.
  void build(const SystemContext& sc,
             const ScenarioLP& scenario,
             const StageLP& stage,
             LinearProblem& lp);

  /// Re-evaluate one cell from the solved state and write it.
  /// @return number of columns written
  int update(SystemLP& sys, const ScenarioLP& scenario, const StageLP& stage);

  /// Re-evaluate the inflow-dependent bounds of every cell on @p li, a
  /// clone or the LP itself, with the state of the last `update`.
  /// @return whether a row bound was written (a write that is not a pure
  ///         column-bound change).
  bool apply_inflows(LinearInterface& li) const;

  /// Record the `prev_sol` values of this LP from its physical solution
  /// @p sol, for the next stage.  Called after every optimal forward solve.
  void capture_solution(const ScaledView& sol);

  /// Emit `OperationTable/<output>_sol` (one column per table uid) with the
  /// values of the last `build` / `update`.
  void add_to_output(OutputContext& out) const;

  /// Outputs of the last `build` / `update` of a cell; nullptr if unknown.
  [[nodiscard]] const OperationValues* values(ScenarioUid scenario,
                                              StageUid stage) const;

private:
  using Key = std::tuple<ScenarioUid, StageUid>;

  /// Stage-mean inflow: constant + sum(weight x column bound).
  struct InflowRead
  {
    const OperationInput* input {};
    std::vector<std::pair<ColIndex, double>> terms {};
    double constant {0.0};
  };
  struct VolumeRead
  {
    std::string reservoir {};
    ReservoirRefCache cache {};
  };
  struct RightRead
  {
    std::string right {};
    Uid uid {unknown_uid};
    std::optional<ColIndex> eini_col {};
    double initial {0.0};
  };
  /// Reference `class('name').attribute` of a `prev_sol` input.
  struct SolvedRef
  {
    std::string class_name {};
    std::string element {};
    std::string attribute {};
  };
  /// Stage mean of one `prev_sol` reference: constant + sum(weight x col).
  struct SolvedMean
  {
    std::string key {};  ///< The `prev_sol` text
    std::vector<std::pair<ColIndex, double>> terms {};
    double constant {0.0};
  };
  using SolvedValues = std::map<std::string, double, std::less<>>;
  struct FlowWrite
  {
    std::vector<ColIndex> cols {};
    OptName fmin {};
    OptName fmax {};
  };
  /// User constraint row: its bounds at zero table values and the terms
  /// that move them.
  struct RowWrite
  {
    RowIndex row {};
    double low {0.0};
    double upp {0.0};
    std::vector<std::pair<std::string, double>> terms {};
    bool uses_inflow {false};  ///< Some term follows the stage's inflow
  };
  struct LedgerWrite
  {
    RowIndex row {};
    ColIndex eini_col {};
    ColIndex start_col {};
    double coeff {0.0};  ///< Balance coefficient of `eini_col`
    double cap {0.0};
    OptName set_if {};
    OptName set {};
    OptName add {};
    /// Incoming balance of the `reset_debit_right`, taken off a set start.
    std::optional<ColIndex> debit_col {};
    std::string debit_right {};
    ResetDebitMode debit_mode {ResetDebitMode::spent};
    double debit_cap {0.0};  ///< emax of the debit right (`remaining`)
    /// The debit coefficient was written once: keep writing it.
    bool debit_active {false};
    /// Reservoir whose initial volume the set start follows.
    std::optional<ColIndex> volume_col {};
    std::string volume_name {};
    OptName slope {};
    bool volume_active {false};  ///< As `debit_active`
  };
  /// Stage start of a ledger: value of `start_col` and the two slopes.
  struct LedgerStart
  {
    bool keeps {true};  ///< The incoming balance carries over
    double volume {0.0};
    double debit_slope {0.0};  ///< d(start) / d(debit balance)
    double volume_slope {0.0};  ///< d(start) / d(reservoir volume)
  };
  struct Cell
  {
    OperationStage stage {};
    std::vector<InflowRead> inflows {};
    std::vector<VolumeRead> volumes {};
    std::vector<RightRead> rights {};
    std::vector<FlowWrite> flow_writes {};
    std::vector<LedgerWrite> ledger_writes {};
    std::vector<RowWrite> row_writes {};
    std::vector<SolvedMean> solved_means {};
    /// Solved values of this stage and of the previous one.
    SolvedValues solved {};
    SolvedValues previous_solved {};
    /// State of the last evaluation, by reservoir / right name.
    std::map<std::string, double, std::less<>> state {};
    /// Forward outputs of the previous stage; nullopt = first stage.
    std::optional<OperationValues> previous {};
    OperationValues values {};
  };

  template<typename LowerBound>
  [[nodiscard]] OperationValues evaluate(const Cell& cell,
                                         const LowerBound& col_low) const;

  [[nodiscard]] static LedgerStart ledger_start(const LedgerWrite& write,
                                                const OperationValues& values,
                                                double debit_in,
                                                double volume_in);

  static void write_row(LinearInterface& li,
                        const RowWrite& write,
                        const OperationValues& values);

  OperationTableSet m_tables_ {};
  /// Outputs that depend on the inflow of the stage itself.
  std::set<std::string, std::less<>> m_inflow_outputs_ {};
  std::map<std::string, SolvedRef, std::less<>> m_solved_refs_ {};
  std::map<Key, Cell> m_cells_ {};
};

}  // namespace gtopt
