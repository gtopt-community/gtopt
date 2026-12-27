/**
 * @file      commitment_lp.cpp
 * @brief     LP formulation for unit commitment (three-bin u/v/w model)
 * @date      Tue Apr  8 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements CommitmentLP: creates binary status/startup/shutdown variables,
 * adds the three core UC constraints (logic, gen limits, exclusion),
 * ramp / startup-shutdown envelopes and startup costs, and retro-fits the
 * piecewise heat-rate kink rows with the `u` gating term.  Emission
 * pricing and caps are NOT handled here — see `EmissionSourceLP` /
 * `EmissionZoneLP`.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/cell_partition.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/commitment_power_based.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/transition_integrality.hpp>

namespace gtopt
{

CommitmentLP::CommitmentLP(const Commitment& commitment, const InputContext& ic)
    : Base(commitment, ic, Element::class_name)
    , targets_demand_(object().demand.has_value())
    , is_configuration_(object().is_configuration())
    , is_machine_(object().is_machine())
    , generator_index_((targets_demand_ || is_configuration_ || is_machine_)
                           ? ElementIndex<GeneratorLP> {}
                           : ic.element_index(generator_sid()))
    , demand_index_(targets_demand_
                        ? ic.element_index(DemandLPSId {
                              object().demand.value_or(SingleId {})})
                        : ElementIndex<DemandLP> {})
    , startup_cost_(
          ic, Element::class_name, id(), std::move(object().startup_cost))
    , shutdown_cost_(
          ic, Element::class_name, id(), std::move(object().shutdown_cost))
    , fixed_status_(
          ic, Element::class_name, id(), std::move(object().fixed_status))
    , pmin_(ic, Element::class_name, id(), std::move(object().pmin))
    , ramp_up_(ic, Element::class_name, id(), std::move(object().ramp_up))
    , ramp_down_(ic, Element::class_name, id(), std::move(object().ramp_down))
    , startup_ramp_(
          ic, Element::class_name, id(), std::move(object().startup_ramp))
    , shutdown_ramp_(
          ic, Element::class_name, id(), std::move(object().shutdown_ramp))
    , startup_wear_cost_(
          ic, Element::class_name, id(), std::move(object().startup_wear_cost))
    , wear_hour_cost_(
          ic, Element::class_name, id(), std::move(object().wear_hour_cost))
    , wear_load_cost_(
          ic, Element::class_name, id(), std::move(object().wear_load_cost))
{
  if (object().battery) {
    throw std::runtime_error(std::format(
        "Commitment '{}': its battery mode was not resolved (unknown "
        "battery, or no Converter links it); System::expand_batteries() "
        "must run before the LP is built",
        object().name));
  }
}

bool CommitmentLP::has_chronological_data() const noexcept
{
  const auto& c = commitment();
  return startup_cost_.has_value() || shutdown_cost_.has_value()
      || startup_wear_cost_.has_value() || ramp_up_.has_value()
      || ramp_down_.has_value() || startup_ramp_.has_value()
      || shutdown_ramp_.has_value() || c.min_up_time.has_value()
      || c.has_min_up_by_type() || c.min_down_time.has_value()
      || c.hot_start_cost.has_value() || c.warm_start_cost.has_value()
      || c.cold_start_cost.has_value() || c.max_starts.has_value()
      || c.min_starts.has_value() || c.commitment_period.has_value();
}

namespace
{
/// Process-wide count behind `CommitmentLP::block_note_count` (#1200).
/// Function-local static: constant-initialised, race-free.
[[nodiscard]] std::atomic<std::size_t>& commitment_lp_block_note_hits() noexcept
{
  static std::atomic<std::size_t> hits {0};
  return hits;
}

/// True for 10^k with k >= 3 (1000, 10000, ...): the suppressed-count
/// checkpoints of the non-chronological note.
[[nodiscard]] constexpr bool commitment_lp_note_checkpoint(
    std::size_t n) noexcept
{
  if (n < 1000) {
    return false;
  }
  while (n % 10 == 0) {
    n /= 10;
  }
  return n == 1;
}

/// Hour tolerance of the min up / down carry-over window [h] (and the
/// "no capacity" / "Generator.pmin > 0" tests of its conflicts [MW]).
constexpr double commitment_carry_tol = 1e-9;

/// Position of the stage with uid @p suid in the simulation stage list.
template<typename Stages, typename SUid>
[[nodiscard]] std::size_t stage_position(const Stages& stages, SUid suid)
{
  std::size_t pos = 0;
  for (const auto& st : stages) {
    if (st.uid() == suid) {
      break;
    }
    ++pos;
  }
  return pos;
}
}  // namespace

std::string_view CommitmentLP::setup_long_transition(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    double cycle_len,
    std::span<const std::pair<std::string_view, double>> long_list)
{
  if (long_list.empty()) {
    return {};
  }
  const auto& stages = sc.simulation().stages();
  const auto long_mode = commitment().long_transition_at(
      stage_position(stages, stage.uid()), sc.options().long_transition());
  if (long_mode.empty()) {
    return {};
  }
  if (!m_long_warned_) {
    m_long_warned_ = true;
    std::string dropped;
    for (const auto& [what, hours] : long_list) {
      dropped +=
          std::format("{}{} = {} h", dropped.empty() ? "" : ", ", what, hours);
    }
    SPDLOG_WARN(
        "Commitment {}: long_transition '{}' — dropped {} (> typical "
        "period {} h)",
        commitment().name,
        long_mode,
        dropped,
        cycle_len);
  }
  // Status change between consecutive stages declared on / off: one
  // start (off → on) or shutdown (on → off) per transition, × 1 (not ×
  // the stage weight), as a fixed column carrying the constant cost.
  const auto& blocks = stage.blocks();
  const auto [prev_stage, prev_phase] = sc.simulation().prev_stage(stage);
  if ((long_mode != "on" && long_mode != "off") || blocks.empty()
      || prev_stage == nullptr)
  {
    return long_mode;
  }
  const auto prev_mode =
      commitment().long_transition_at(stage_position(stages, prev_stage->uid()),
                                      sc.options().long_transition());
  const bool start = prev_mode == "off" && long_mode == "on";
  const bool stop = prev_mode == "on" && long_mode == "off";
  if (!start && !stop) {
    return long_mode;
  }
  const auto rep_buid = blocks.front().uid();
  const auto cost = (start ? startup_cost_ : shutdown_cost_)
                        .optval(stage.uid(), rep_buid)
                        .value_or(0.0)
      * CostHelper::cost_factor(scenario.probability_factor(),
                                stage.discount_factor());
  if (cost != 0.0) {
    std::ignore = lp.add_col({
        .lowb = 1.0,
        .uppb = 1.0,
        .cost = cost,
        .class_name = Element::class_name.full_name(),
        .variable_name = start ? StartupTransitionName : ShutdownTransitionName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), rep_buid),
    });
  }
  return long_mode;
}

namespace
{

/// Commitment periods of one stage: the first block of every period,
/// the period of every block, the block uids of every period and the
/// real hours each period covers.  See CommitmentLP::add_to_lp.
struct PeriodLayout
{
  std::vector<size_t> starts;
  std::vector<size_t> block_period;
  std::vector<std::vector<BlockUid>> block_uids;
  std::vector<double> real;
  bool explicit_cells {false};
  /// cyclic daily grid: the first and the last period are the two
  /// pieces of the cell straddling the period start (one status)
  bool wrap_merged {false};
};

/// Node-time commitment grid of one stage: the cell boundaries in stage
/// time (cells [0, τ_1), [τ_1, τ_2), ..., [τ_K, T]) and the tolerance of
/// the half-open node → cell rule.  Empty `bounds` with `active` = one
/// cell for the whole stage.
struct NodeGrid
{
  bool active {false};
  std::vector<double> bounds;
  double tol {1e-9};
  bool wraps {false};  ///< first and last cell are one daily cell
};

template<typename Blocks>
[[nodiscard]] PeriodLayout commitment_period_layout(
    const Blocks& blocks,
    size_t ncyc,
    bool point,
    const NodeGrid& grid,
    double period_hours,
    std::span<const double> node_t,
    std::span<const double> step,
    std::span<const double> cyc_step,
    double cycle_len)
{
  // Period grouping: each entry is the index of the first block in a period.
  // period_starts[k] = index into blocks[] where period k begins.
  // A final sentinel equal to blocks.size() marks the end.
  PeriodLayout out;
  auto& period_starts = out.starts;
  period_starts.push_back(0);
  // Explicit binary grid on block stages: blocks labelled with
  // `commitment_cell` share the status of their cell (refined samplers
  // add continuous blocks only).  A unit's own `commitment_period`
  // (its uniform overlay grid) or a daily grid takes precedence.
  out.explicit_cells = !point && period_hours <= 0.0 && !grid.active
      && std::ranges::any_of(std::span(blocks).first(ncyc),
                             [](const auto& b)
                             { return b.commitment_cell().has_value(); });
  // Node-time grids (point stages: the uniform grid ⌊t_k / P⌋; any
  // stage: the daily `commitment_breaks` grid): node k → the cell
  // holding t_k.  A node exactly on a cell boundary belongs to the
  // LATER cell (its status is the one that starts there); a node at the
  // period end t = T joins the last cell.  Cells holding no node carry
  // no status of their own: the previous cell's status continues over
  // them (starts / stops only happen at a boundary of a cell that holds
  // a node).
  const auto node_cell = [&](size_t i)
  { return cell_of_time(grid.bounds, node_t[i], grid.tol); };
  const auto cell_start = [&](size_t c)
  { return c == 0 ? 0.0 : grid.bounds[c - 1]; };
  if (grid.active) {
    for (size_t i = 1; i < ncyc; ++i) {
      if (node_cell(i) != node_cell(i - 1)) {
        period_starts.push_back(i);
      }
    }
  } else if (out.explicit_cells) {
    for (size_t i = 1; i < ncyc; ++i) {
      if (blocks[i].commitment_cell() != blocks[i - 1].commitment_cell()) {
        period_starts.push_back(i);
      }
    }
  } else if (period_hours > 0.0) {
    // Periods are unions of whole cells (block stages: the blocks; point
    // stages: the quadrature cells): cell k joins period ⌊mid_k / P⌋ —
    // a nominal boundary inside a cell snaps to its nearer end, so the
    // period duration is exactly the sum of its cell lengths.  See
    // cell_partition.hpp.
    for (const auto j : snap_period_boundaries(cyc_step, period_hours, point)) {
      period_starts.push_back(j + 1);
    }
  } else {
    // One period per block
    for (size_t i = 1; i < ncyc; ++i) {
      period_starts.push_back(i);
    }
  }
  const auto nperiods = period_starts.size();

  // Map every block index → its period index, AND materialise per-period
  // block-uid vectors used by the IntegerVariable registry fan-out
  // (consumed by both the u/v/w loop below and the startup-tier loop).
  auto& block_period = out.block_period;
  auto& period_block_uids = out.block_uids;
  block_period.assign(blocks.size(), 0);
  period_block_uids.resize(nperiods);
  for (size_t p = 0; p < nperiods; ++p) {
    const auto start = period_starts[p];
    const auto end = (p + 1 < nperiods) ? period_starts[p + 1] : ncyc;
    period_block_uids[p].reserve(end - start);
    for (size_t i = start; i < end; ++i) {
      block_period[i] = p;
      period_block_uids[p].push_back(blocks[i].uid());
    }
  }
  // Cell lengths of every period (real hours) — the durations counted
  // by min up/down, start tiers and start windows.
  auto& period_real = out.real;
  period_real.assign(nperiods, 0.0);
  if (grid.active) {
    // the cells of the period (up to the next cell with a node)
    for (size_t p = 0; p < nperiods; ++p) {
      const double t0 =
          (p == 0) ? 0.0 : cell_start(node_cell(period_starts[p]));
      const double t1 = (p + 1 < nperiods)
          ? cell_start(node_cell(period_starts[p + 1]))
          : cycle_len;
      period_real[p] = t1 - t0;
    }
    // The cell straddling the start of a cyclic daily period: its two
    // pieces (first and last period) are one cell when both hold a node.
    out.wrap_merged = grid.wraps && nperiods >= 2 && ncyc >= 2
        && node_cell(0) == 0 && node_cell(ncyc - 1) == grid.bounds.size();
  } else {
    for (size_t i = 0; i < blocks.size(); ++i) {
      period_real[block_period[i]] += step[i];
    }
  }
  return out;
}

/// Bounds of the status column u of one period.  Precedence (highest →
/// lowest):
///   0. a declared long-transition status (@p long_mode "on" / "off")
///      pins u to 1 / 0 — it wins over the schedule and must_run.
///   1. ``fixed_status`` schedule entry (@p pin) for this (stage, block) —
///      if set to a value in ``[0, 1]``, pins ``u`` to that value
///      (rounded at 0.5 to 0 or 1).  Values *outside* ``[0, 1]`` are
///      reserved as the "no-pin" sentinel so the schedule can pin some
///      blocks and leave others free without juggling a proper nullable
///      cell type (UC.jl's ``Commitment status`` arrays can contain
///      ``null`` for un-pinned blocks; the converter emits ``-1.0``
///      there).
///   2. ``must_run`` flag — forces ``u >= 1`` for the whole stage.
///   3. Default — ``u`` in ``[0, 1]``.
[[nodiscard]] std::pair<double, double> status_bounds(
    std::optional<double> pin, bool must_run, std::string_view long_mode)
{
  if (long_mode == "on") {
    return {1.0, 1.0};
  }
  if (long_mode == "off") {
    return {0.0, 0.0};
  }
  if (pin && *pin >= 0.0 && *pin <= 1.0) {
    const auto pinned = (*pin >= 0.5) ? 1.0 : 0.0;
    return {pinned, pinned};
  }
  return {must_run ? 1.0 : 0.0, 1.0};
}

/// Node-time grid of one stage: the daily `commitment_breaks` grid
/// (@p daily_breaks non-empty; @p start_hour = clock time of the stage
/// start), else — on point stages with the default grid
/// (@p uniform_point) — the uniform grid of @p period_hours cells.
/// Inactive otherwise.
[[nodiscard]] NodeGrid make_node_grid(std::span<const Real> daily_breaks,
                                      double start_hour,
                                      double cycle_len,
                                      bool cyclic,
                                      bool uniform_point,
                                      double period_hours)
{
  NodeGrid grid;
  if (!daily_breaks.empty()) {
    grid.active = true;
    grid.bounds = daily_cell_bounds(daily_breaks, start_hour, cycle_len);
    grid.wraps =
        cyclic && daily_cells_wrap(daily_breaks, start_hour, cycle_len);
  } else if (uniform_point && period_hours > 0.0) {
    const auto ncells = std::max<long>(
        1, static_cast<long>(std::ceil((cycle_len / period_hours) - 1e-9)));
    grid.active = true;
    grid.tol = 1e-9 * period_hours;
    grid.bounds.reserve(static_cast<size_t>(ncells - 1));
    for (long c = 1; c < ncells; ++c) {
      grid.bounds.push_back(static_cast<double>(c) * period_hours);
    }
  }
  return grid;
}

/// Length of the unit's commitment periods on one stage [h]; 0 = one
/// period per block.  Point stages never put a status on the nodes: the
/// commitment lives on a UNIFORM grid of P = max(commitment_period, 1 h)
/// cells (default 1 h) laid over the stage period, independent of the
/// node set; every node inherits the status of the cell containing its
/// time t_k.
template<typename Blocks>
[[nodiscard]] double resolve_period_hours(const Commitment& uc,
                                          const Blocks& blocks,
                                          std::span<const double> cyc_step,
                                          bool chronological,
                                          bool point,
                                          bool power_based)
{
  if (!chronological) {
    return 0.0;
  }
  // Smallest cell of the stage: the resolution floor of
  // `commitment_period = "auto"`.
  double resolution = 0.0;
  for (const double dt : cyc_step) {
    if (dt > 0.0 && (resolution == 0.0 || dt < resolution)) {
      resolution = dt;
    }
  }
  const double h = uc.commitment_period_hours(resolution);
  if (point && uc.uses_legacy_point_grid()) {
    // previous behaviour: per node ("block") or quadrature cells
    return h > 0.0 ? std::max(h, 1.0) : h;
  }
  // Power-based units keep their binaries on a commitment grid of at
  // least 1 h: sub-hourly blocks refine the power points only.  An
  // explicit `commitment_grid` ("block": one status per block) and
  // blocks labelled with `commitment_cell` keep their own grid.
  if (power_based && !uc.commitment_grid.has_value() && h <= 0.0
      && resolution > 0.0 && resolution < 1.0 - 1e-9
      && std::ranges::none_of(
          blocks,
          [](const auto& b) { return b.commitment_cell().has_value(); }))
  {
    return 1.0;
  }
  return point ? std::max(h, 1.0) : h;
}

/// Capacity of the per-block wear holders of `CommitmentLP::add_to_lp`,
/// only when a wear cost is set (kept out of add_to_lp, which sits at
/// the readability-function-size statement limit).
void commitment_reserve_wear_holders(bool has_wear,
                                     std::size_t n,
                                     BIndexHolder<double>& wear_a,
                                     BIndexHolder<double>& wear_b,
                                     BIndexHolder<double>& wear_pmin)
{
  if (has_wear) {
    map_reserve_all(n, wear_a, wear_b, wear_pmin);
  }
}

/// `commitment_cross_stage`: whether the stage boundary at clock hour
/// @p start_hour lies inside a daily commitment cell (no break there).
[[nodiscard]] bool cross_boundary_inside_cell(std::span<const Real> breaks,
                                              double start_hour)
{
  const double h = std::fmod(start_hour, 24.0);
  return !breaks.empty()
      && std::ranges::none_of(breaks,
                              [h](Real b)
                              {
                                const double d =
                                    std::fabs(std::fmod(b, 24.0) - h);
                                return d < 1e-6 || std::fabs(d - 24.0) < 1e-6;
                              });
}

/// `commitment_cross_stage`: what a stage leaves to the next stage of the
/// phase — the trailing periods (with those inherited from linked earlier
/// stages, @p linked) whose min up / down or start-tier window of
/// @p window hours can still run past the stage end (the last period
/// always: the next stage's incoming status), the last block's dispatch /
/// status, and the hours since the last restart point (@p since_restart_in
/// = hours before this stage, unset when unknown).
[[nodiscard]] CommitmentCrossTail make_cross_tail(
    const CommitmentCrossTail* linked,
    std::span<const BlockLP> blocks,
    StageUid stage_uid,
    std::span<const size_t> period_starts,
    std::span<const double> period_real,
    const BIndexHolder<ColIndex>& ucols,
    std::span<const ColIndex> period_vcol,
    std::span<const ColIndex> period_wcol,
    const BIndexHolder<ColIndex>& generation_cols,
    const BIndexHolder<ColIndex>& block_ucol,
    double window,
    std::optional<double> since_restart_in)
{
  CommitmentCrossTail tail;
  if (linked != nullptr) {
    tail.history = linked->history;
  }
  if (since_restart_in.has_value()) {
    double stage_hours = 0.0;
    for (const double h : period_real) {
      stage_hours += h;
    }
    tail.since_restart = *since_restart_in + stage_hours;
  }
  for (size_t p = 0; p < period_starts.size(); ++p) {
    const auto buid = blocks[period_starts[p]].uid();
    tail.history.push_back(CommitmentCrossPeriod {
        .ucol = ucols.at(buid),
        .vcol = period_vcol[p],
        .wcol = period_wcol[p],
        .hours = period_real[p],
        .stage_uid = stage_uid,
        .buid = buid,
    });
  }
  auto first_keep = tail.history.size() - 1;
  double suffix = tail.history.back().hours;
  while (first_keep > 0) {
    const double longer = suffix + tail.history[first_keep - 1].hours;
    if (longer >= window) {
      break;
    }
    suffix = longer;
    --first_keep;
  }
  tail.history.erase(
      tail.history.begin(),
      tail.history.begin() + static_cast<std::ptrdiff_t>(first_keep));
  for (const auto& block : blocks | std::views::reverse) {
    if (const auto it = generation_cols.find(block.uid());
        it != generation_cols.end())
    {
      tail.last_gcol = it->second;
      tail.last_ucol = block_ucol.at(block.uid());
      break;
    }
  }
  return tail;
}

/// `commitment_cross_stage`: min up (@p up) / min down windows of
/// @p hours that start in a period of an earlier linked stage (@p hist)
/// and run past that stage's end, continued over this stage's periods
/// (@p stage_ucols / @p stage_hours, cut at this stage's end; the next
/// stage adds the longer row).  up: Σ u − n·v ≥ 0; down: Σ u + n·w ≤ n.
/// @p proto carries the row labels.
void add_cross_min_windows(LinearProblem& lp,
                           std::span<const CommitmentCrossPeriod> hist,
                           std::span<const ColIndex> stage_ucols,
                           std::span<const double> stage_hours,
                           double hours,
                           bool up,
                           const SparseRow& proto,
                           ScenarioUid scenario_uid,
                           StageUid stage_uid)
{
  if (hours <= 0.0) {
    return;
  }
  for (size_t i = 0; i < hist.size(); ++i) {
    double accum = 0.0;
    for (size_t j = i; j < hist.size(); ++j) {
      accum += hist[j].hours;
    }
    if (accum >= hours - 1e-9) {
      continue;  // the window closes inside the earlier stage
    }
    std::vector<ColIndex> window;
    for (size_t j = i; j < hist.size(); ++j) {
      window.push_back(hist[j].ucol);
    }
    for (size_t q = 0; q < stage_ucols.size() && accum < hours - 1e-9; ++q) {
      window.push_back(stage_ucols[q]);
      accum += stage_hours[q];
    }
    const auto n = static_cast<double>(window.size());
    auto row = proto;
    row.context = make_block_context(scenario_uid, stage_uid, hist[i].buid);
    row.bound(up ? 0.0 : -SparseRow::DblMax, up ? SparseRow::DblMax : n);
    for (const auto ucol : window) {
      row[ucol] = 1.0;
    }
    row[up ? hist[i].vcol : hist[i].wcol] = up ? -n : n;
    std::ignore = lp.add_row(std::move(row));
  }
}

/// Hours before a stage since the last restart point: 0 at a restart
/// (no predecessor: the stage starts from `initial_status`), the linked
/// predecessor's count when linked, unknown after an OFF stage.
[[nodiscard]] std::optional<double> commitment_lp_hours_since_restart(
    const CommitmentCrossTail* prev, bool linked) noexcept
{
  if (prev == nullptr) {
    return 0.0;
  }
  if (linked) {
    return prev->since_restart;
  }
  return std::nullopt;
}

}  // namespace

std::optional<double> CommitmentLP::gated_pmax_if_finite(
    const LinearProblem& lp, ColIndex gcol)
{
  const auto pmax = lp.get_col_uppb(gcol);
  // The unbounded sentinel is DblMax, or the solver infinity once the
  // LP clamps bounds to it (CPLEX 1e20, HiGHS 1e30).
  const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);
  if (std::isfinite(pmax) && !is_infinity(pmax, inf_lim)) [[likely]] {
    return pmax;
  }
  return std::nullopt;
}

bool CommitmentLP::gate_needs_finite_pmax() const noexcept
{
  const auto& c = commitment();
  return startup_cost_.has_value() || shutdown_cost_.has_value()
      || startup_wear_cost_.has_value() || wear_hour_cost_.has_value()
      || wear_load_cost_.has_value() || ramp_up_.has_value()
      || ramp_down_.has_value() || startup_ramp_.has_value()
      || shutdown_ramp_.has_value() || c.hot_start_cost.has_value()
      || c.warm_start_cost.has_value() || c.cold_start_cost.has_value()
      || c.noload_cost.value_or(0.0) != 0.0
      || c.noload_fuel.value_or(0.0) != 0.0;
}

std::optional<double> CommitmentLP::gate_pmax_or_vacuous(
    const LinearProblem& lp,
    const ScenarioLP& scenario,
    const StageLP& stage,
    ColIndex gcol,
    BlockUid buid,
    std::string_view target,
    bool block_needs_pmax) const
{
  if (const auto pmax = gated_pmax_if_finite(lp, gcol)) [[likely]] {
    return pmax;
  }
  if (block_needs_pmax || gate_needs_finite_pmax()) {
    return finite_gated_pmax(lp, scenario, stage, gcol, buid, target);
  }
  // Logged per block at debug; the battery case is logged once by
  // System::expand_batteries.
  SPDLOG_DEBUG(
      "Commitment '{}': {} '{}' has no finite upper bound and "
      "the commitment uses no Pmax: gen_upper of block {} "
      "omitted",
      commitment().name,
      targets_demand_ ? "demand" : "generator",
      target,
      buid);
  return std::nullopt;
}

double CommitmentLP::finite_gated_pmax(const LinearProblem& lp,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       ColIndex gcol,
                                       BlockUid buid,
                                       std::string_view target) const
{
  if (const auto pmax = gated_pmax_if_finite(lp, gcol)) [[likely]] {
    return *pmax;
  }
  fail_lp(*this,
          scenario,
          stage,
          {
              .field = "pmax",
              .value = "unbounded",
              .expected = "a finite upper bound on the committed unit "
                          "(Generator.pmax / capacity, Demand.lmax; a "
                          "battery: pmax_discharge / pmax_charge or its "
                          "power axis)",
              .detail = std::format(
                  "{} '{}' has no finite upper bound in block {}: the "
                  "commitment needs a finite ceiling (Pmax) as the big-M "
                  "of its pmin / ramps / costs (gen <= Pmax*u, ramp and "
                  "wear defaults); an unbounded value cannot be stamped "
                  "into a matrix coefficient",
                  targets_demand_ ? "demand" : "generator",
                  target,
                  buid),
              .block = buid,
          });
}

double CommitmentLP::resolve_start_wear(const ScenarioLP& scenario,
                                        const StageLP& stage,
                                        BlockUid rep_buid,
                                        BIndexHolder<double>& coefs) const
{
  // Wear part of a start (`startup_wear_cost`, default off): a separate
  // $/start adder on v, kept apart from the fuel / energy start cost (and
  // from the hot / warm / cold tiers, which carry their own columns) so
  // the outputs can split it.
  const auto start_wear =
      startup_wear_cost_.optval(stage.uid(), rep_buid).value_or(0.0);
  if (!std::isfinite(start_wear) || start_wear < 0.0) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "startup_wear_cost",
                .detail = std::format(
                    "block {}: startup_wear_cost = {} must be finite and >= 0",
                    rep_buid,
                    start_wear),
            });
  }
  if (start_wear != 0.0) {
    coefs[rep_buid] = start_wear;
  }
  return start_wear;
}

void CommitmentLP::add_operation_wear(LinearProblem& lp,
                                      const ScenarioLP& scenario,
                                      const StageLP& stage,
                                      const BlockLP& block,
                                      const WearBlock& wb,
                                      BIndexHolder<double>& wear_a,
                                      BIndexHolder<double>& wear_b,
                                      BIndexHolder<double>& wear_pmin) const
{
  // Operation wear (`wear_hour_cost` a, `wear_load_cost` b): cost
  // a·u + b·(p − Pmin·u) per hour, i.e. coefficient (a − b·Pmin) on u
  // and b on p.  Linear, so it holds for a relaxed u and with an
  // expanded capacity.  b may be negative (low-load penalty); the hourly
  // wear must stay >= 0 on [Pmin, Pmax]: a >= 0 and a + b·(Pmax − Pmin)
  // >= 0.
  const auto buid = block.uid();
  const auto wa = wear_hour_cost_.optval(stage.uid(), buid);
  const auto wbv = wear_load_cost_.optval(stage.uid(), buid);
  if (!wa && !wbv) {
    return;
  }
  const double a = wa.value_or(0.0);
  const double b = wbv.value_or(0.0);
  const double span = wb.pmax - wb.pmin;
  const bool bad_a = !std::isfinite(a) || a < 0.0;
  const bool bad_b = !std::isfinite(b)
      || (b < 0.0 && (!std::isfinite(span) || a + (b * span) < 0.0));
  if (bad_a || bad_b) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = bad_a ? "wear_hour_cost" : "wear_load_cost",
                .detail = std::format(
                    "block {}: operation wear a = {}, b = {} must give "
                    "a >= 0 and a + b·(Pmax − Pmin) = {} >= 0 "
                    "(Pmin = {}, Pmax = {})",
                    buid,
                    a,
                    b,
                    a + (b * span),
                    wb.pmin,
                    wb.pmax),
            });
  }
  if (a == 0.0 && b == 0.0) {
    return;
  }
  lp.col_at(wb.ucol).cost +=
      CostHelper::block_ecost(scenario, stage, block, a - (b * wb.pmin));
  lp.col_at(wb.gcol).cost += CostHelper::block_ecost(scenario, stage, block, b);
  wear_a[buid] = a;
  wear_b[buid] = b;
  wear_pmin[buid] = wb.pmin;
}

namespace
{
/// Scale the heat-rate breakpoints of @p gen with the status in
/// @p status_cols: `p − δ_k ≤ bp_k`  →  `p − δ_k − bp_k·u ≤ 0`.
void gate_heat_rate_kinks(const GeneratorLP& gen,
                          const std::tuple<ScenarioUid, StageUid>& st_key,
                          const BIndexHolder<ColIndex>& status_cols,
                          LinearProblem& lp)
{
  const auto& kink_rows = gen.heat_rate_kink_rows();
  const auto& breakpoints = gen.heat_rate_kink_breakpoints();
  if (status_cols.empty() || kink_rows.size() != breakpoints.size()) {
    return;
  }
  for (std::size_t k = 0; k < kink_rows.size(); ++k) {
    const auto kit = kink_rows[k].find(st_key);
    if (kit == kink_rows[k].end()) {
      continue;
    }
    for (const auto& [buid, krow] : kit->second) {
      const auto ucol_it = status_cols.find(buid);
      if (ucol_it == status_cols.end()) {
        continue;
      }
      auto& row = lp.row_at(krow);
      row[ucol_it->second] = -breakpoints[k];
      row.uppb = 0.0;
    }
  }
}

/// Gated columns and name of a commitment target (see add_to_lp).
struct CommitmentGatedTarget
{
  const BIndexHolder<ColIndex>* cols;
  std::string_view name;
};

/// The gated columns of a Generator, a Demand or (neither) the
/// configuration aggregate, with the name used by the big-M errors.
[[nodiscard]] CommitmentGatedTarget commitment_gated_target(
    const ScenarioLP& scenario,
    const StageLP& stage,
    const GeneratorLP* generator_ptr,
    const DemandLP* demand_ptr,
    const BIndexHolder<ColIndex>& aggregate_cols,
    std::string_view commitment_name)
{
  if (generator_ptr != nullptr) {
    return {
        .cols = &generator_ptr->lookup_generation_cols(scenario, stage),
        .name = generator_ptr->generator().name,
    };
  }
  if (demand_ptr != nullptr) {
    return {
        .cols = &demand_ptr->lookup_load_cols(scenario, stage),
        .name = demand_ptr->demand().name,
    };
  }
  return {
      .cols = &aggregate_cols,
      .name = commitment_name,
  };
}
}  // namespace

// One linear pass over the u/v/w model; the configuration and member
// parts live in add_aggregate_cols / add_member_to_lp /
// add_member_coupling.
// NOLINTNEXTLINE(readability-function-size)
bool CommitmentLP::add_to_lp(SystemContext& sc,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             LinearProblem& lp)
{
  // `commitment_cross_stage` (#1214): a chronological stage where
  // the commitment (or its unit) is out of service leaves the unit OFF,
  // so the next stage of the phase comes in off (it does not restart
  // from `initial_status`, which would hand it a free start).
  // The min up / down carry-over window (`initial_hours`) runs on over
  // an out-of-service stage: an OFF window elapses there (the unit is
  // off), an ON window is cut (the unit cannot stay on; warned).
  const auto leave_off = [&]
  {
    if (stage.is_chronological() && !commitment().is_cyclic()) {
      const auto* prev = sc.options().commitment_cross_stage()
          ? cross_stage_prev(sc, scenario, stage)
          : nullptr;
      cross_tails_[{scenario.uid(), stage.uid()}] = CommitmentCrossTail {
          .off = true,
          .history = {},
          .last_gcol = {},
          .last_ucol = {},
          .since_restart = {},
          .carry_left = carry_left_out_of_service(sc, stage, prev),
      };
    }
    return true;
  };
  if (!is_active(stage)) {
    return leave_off();
  }

  // The formulation follows the stage.  A chronological stage gets the
  // full intertemporal model (logic u − u₋₁ − v + w, startup/shutdown,
  // ramps, min up/down, start tiers and counts).  A non-chronological
  // (block / representative) stage has no block order, so it gets the
  // block formulation: one status u per block with only the C2 rows
  // ``g ≤ Pmax·u`` and ``g ≥ Commitment.pmin·u`` (same pmin as the full
  // model); startup / shutdown / no-load / ramp / min up-down /
  // commitment_period data is ignored there.  Reserve gating, inertia
  // and PAMPL accessors are shared by both.
  const bool chronological = stage.is_chronological();

  // Gated element: a Generator (classic) or a Demand (e.g.
  // a battery charge mode).  The u/v/w model is the same; the
  // generator-only parts (initial generation, heat-rate kinks, reserve
  // headroom, power-based rows) are skipped for a Demand.
  // A configuration commitment gates neither: its gated column is the
  // aggregate output Σ_k p_k it builds itself (add_aggregate_cols).
  const GeneratorLP* generator_ptr = nullptr;
  const DemandLP* demand_ptr = nullptr;
  if (targets_demand_) {
    demand_ptr = &sc.element(demand_index_);
    // cppcheck-suppress danglingTemporaryLifetime ; element() is a ref
    if (!demand_ptr->is_active(stage)) {
      return leave_off();
    }
  } else if (targets_generator()) {
    generator_ptr = &sc.element(generator_index_);
  }
  const bool skip_all = sc.options().model_options().skip_commitment.value_or(
      DefaultRef<Bool> {"model", "skip-commitment"});
  // cppcheck-suppress danglingTemporaryLifetime ; element() is a ref
  if (generator_ptr != nullptr && !generator_ptr->is_active(stage)) {
    if (!skip_all) {
      add_status_sum_rows(sc, scenario, stage, lp, {});
    }
    return leave_off();
  }
  BIndexHolder<ColIndex> aggregate_cols;
  if (is_configuration_ && !skip_all) {
    aggregate_cols = add_aggregate_cols(sc, scenario, stage, lp);
  }

  // Tolerant lookup: same rationale as the patch at
  // ``source/reserve_provision_lp.cpp:264`` — when every block of
  // ``(scenario, stage)`` was elided by the P1 zero-pmax optimization
  // (all-zero pmax_profile, e.g. PLEXOS-must-OFF units forced via
  // ``--use-plexos-gen-cap``), the outer ``generation_cols`` key is
  // absent and ``generation_cols_at`` would throw.
  // ``lookup_generation_cols`` returns an empty inner holder; the
  // per-block ``generation_cols.find(buid)`` checks below safely
  // iterate zero times and no commitment row is emitted for blocks
  // without a dispatchable gen column.
  const auto [generation_cols_ptr, target_name] =
      commitment_gated_target(scenario,
                              stage,
                              generator_ptr,
                              demand_ptr,
                              aggregate_cols,
                              commitment().name);
  const auto& generation_cols = *generation_cols_ptr;
  const auto& blocks = stage.blocks();

  // `skip_commitment` (gtopt-daily LP levels): the commitment contributes
  // nothing — not even its pmin as a floor (that would drag the u-gating
  // back in).  Only Generator.pmin applies, as if the element had no
  // commitment at all.
  if (skip_all) {
    return true;
  }

  // Member of a configuration commitment: its continuous share u_k and
  // committed band only; the configuration owns y, v, w and the rest.
  if (is_member()) {
    return add_member_to_lp(
        sc, scenario, stage, lp, generation_cols, target_name);
  }

  // Time structure.  Every stage is a partition into cells of length
  // `step[k]` = the block's real duration (on `Stage.sampling = "point"`
  // stages: the Clenshaw–Curtis weight w_k, cell [τ_{k−1}, τ_k] with
  // τ_k = Σ_{j≤k} w_j; each node t_k lies inside its cell).  All
  // duration logic — commitment periods, min up/down and start windows —
  // counts these cell lengths, so it agrees with the energy / cost
  // quadrature.  Node times only enter the ramps (a derivative of the
  // continuous function): `back_step[k]` = t_k − t_{k−1} (t_1 − t_0 at the
  // first node) on point stages, the block length otherwise.
  const bool point = stage.point_sampling();
  std::vector<double> step(blocks.size(), 0.0);
  std::vector<double> back_step(blocks.size(), 0.0);
  std::vector<double> node_t(blocks.size());
  double cycle_len = 0.0;  ///< real length of the stage period [h]
  {
    double clock = 0.0;
    for (size_t i = 0; i < blocks.size(); ++i) {
      const double real_dt = stage.real_duration(blocks[i]);
      node_t[i] = blocks[i].time().value_or(clock + (0.5 * real_dt));
      clock += real_dt;
      step[i] = real_dt;
      back_step[i] = real_dt;
    }
    if (point && blocks.size() >= 2) {
      for (size_t i = 0; i < blocks.size(); ++i) {
        back_step[i] =
            i > 0 ? node_t[i] - node_t[i - 1] : node_t[1] - node_t[0];
      }
    }
    cycle_len = stage.period_hours().value_or(clock);
  }

  // ── Cyclic commitment (`cycle = "stage"`): the stage is a typical
  // period repeated in a cycle.  The first transition wraps to the last
  // period, windows and ramps wrap, no initial state is used.  Periodic
  // point grids carry N distinct nodes (a Lobatto end node t_N ≡ t_0 is
  // dropped by the converter and its weight added to node 0).  The block
  // formulation (non-chronological stage) has no inter-block coupling,
  // so nothing wraps there.
  const bool cyclic = chronological && commitment().is_cyclic();
  const size_t ncyc = blocks.size();
  if (cyclic && point && blocks.size() >= 2) {
    // backward step of the first node across the period end
    back_step[0] = node_t[0] + cycle_len - node_t[ncyc - 1];
  }
  // Start / shutdown events are counted per cycle; a typical period
  // standing for `duration / period_hours` repetitions pays them that
  // many times (energy costs already scale through the durations).
  const double cycle_weight =
      (cyclic && stage.period_hours() && *stage.period_hours() > 0.0)
      ? stage.duration() / *stage.period_hours()
      : 1.0;

  // ── Long-transition units: a cyclic unit whose min up / down time or
  // start window exceeds the typical period T cannot honour them within
  // the cycle.  The declared handling (`long_transition`: on / off /
  // no_uc, validated upstream — undeclared units are an error there)
  // drops those constraints.
  // Only the chronological model has windows that can exceed the period.
  const auto long_list = chronological
      ? commitment().long_constraints(cycle_len)
      : decltype(commitment().long_constraints(cycle_len)) {};
  const auto long_mode =
      setup_long_transition(sc, scenario, stage, lp, cycle_len, long_list);
  const bool drop_long = !long_mode.empty();
  if (long_mode == "no_uc") {
    // plain continuous generator: no commitment, pmin relaxed to 0
    for (const auto& block : blocks) {
      if (const auto it = generation_cols.find(block.uid());
          it != generation_cols.end())
      {
        lp.set_col_lowb(it->second, 0.0);
      }
    }
    return true;
  }
  const auto drops = [&](std::string_view what)
  {
    return drop_long
        && std::ranges::any_of(long_list,
                               [&](const auto& c) { return c.first == what; });
  };

  // Minimum up times by start type (`hot_ / warm_ / cold_min_up_time`):
  // the start-type columns exist and are exact, with or without tier
  // costs.  Types that cannot be told apart (no or inverted thresholds,
  // rejected by the validation) fall back to the longest time for every
  // start.
  const bool min_up_by_type = chronological
      && commitment().uses_min_up_by_type() && !drops("min_up_time");

  if (blocks.empty()) {
    return true;
  }

  // ── LP-size: skip the whole commitment when the generator elided
  // every generation column for this (scenario, stage) ───────────────
  // ``lookup_generation_cols`` is empty precisely when the generator
  // emitted no dispatch column at all — every block was P1-skipped
  // (all-zero pmax) or ``--use-plexos-gen-cap`` forced the unit OFF.
  // In that case the status/startup/shutdown binaries (u/v/w) and all
  // the C1/C3/min-up/min-down/max-starts rows would couple to nothing
  // physical: Phase B already `continue`s on every block (no gcol to
  // bind), leaving the binaries orphaned.  Returning here drops those
  // orphan columns and rows entirely, consistent with the elided
  // generation column.
  //
  // Write-out rule: a generator with no dispatch column is OFF for the
  // whole (scenario, stage), so its commitment is identically
  // ``status = startup = shutdown = 0``, written as explicit zeros like
  // its generation.
  // (A machine commitment has no output by design: its status stays.)
  if (generation_cols.empty() && !is_machine_) {
    if (sc.options().lp_reduction()) {
      for (const auto& block : blocks) {
        add_zero_cell(zero_status_, scenario, stage, block.uid());
        if (chronological) {
          add_zero_cell(zero_transitions_, scenario, stage, block.uid());
        }
      }
    }
    add_status_sum_rows(sc, scenario, stage, lp, {});
    // `commitment_cross_stage`: the unit ends this stage OFF.
    return leave_off();
  }

  // ONE INFO note per process (#1200): LPs rebuilt per cell / iteration
  // repeated a per-instance note 11M times.  The run-level WARNING (or
  // error) listing every affected commitment comes from
  // `validate_planning` (`model_options.uc_nonchronological_data`,
  // #1159); later hits are only counted, with a checkpoint line at
  // 1000, 10000, ...
  if (!chronological && has_chronological_data()) {
    const auto hits =
        commitment_lp_block_note_hits().fetch_add(1, std::memory_order_relaxed)
        + 1;
    if (hits == 1) {
      SPDLOG_INFO(
          "Commitment '{}': non-chronological stage {} uses the per-block "
          "formulation; startup/shutdown/ramp/min up-down data is ignored "
          "there (no-load cost / fuel is charged per block; see "
          "model_options.uc_nonchronological_data).  Logged once per run: "
          "validate_planning lists every affected commitment",
          commitment().name,
          stage.uid());
    } else if (commitment_lp_note_checkpoint(hits)) {
      SPDLOG_INFO(
          "Commitment non-chronological per-block note: {} occurrences so "
          "far ({} suppressed)",
          hits,
          hits - 1);
    }
  }

  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto cuid = uid();

  // Resolve commitment parameters
  // No-load cost applies in both formulations: noload·u·duration per
  // period (one block per period on the block formulation).
  const auto noload = commitment().noload_cost.value_or(0.0);
  // Startup / shutdown costs are now per-(stage, block) schedules
  // (``OptTBRealSched``), resolved at the period's representative block
  // inside the loop below (see ``v_cost`` / ``w_cost``).  A scalar or
  // per-stage JSON input broadcasts to every block, so this reproduces
  // the legacy per-stage cost byte-for-byte while letting a single-stage
  // PLEXOS conversion carry a per-period Gen_StartCost profile.
  // Rounded at 0.5 (as LineCommitment does) so the first period's C1
  // RHS is integral: with an integral u, v[0] / w[0] are then forced to
  // {0, 1} by C1 + C3a / C3b like every other period.
  const auto initial_u =
      (commitment().initial_status.value_or(0.0) >= 0.5) ? 1.0 : 0.0;
  // ``initial_power`` (≡ ``p_prev`` at the first block of the
  // planning horizon) defaults to 0.  When ``initial_u = 1`` and
  // pmin > 0, this default forces the LP's first-block ramp-up to
  // be infeasible whenever the ramp limit < pmin (the case that
  // exposed the bug: RTS-GMLC ``216_STEAM_1`` with pmin = 62,
  // ramp_up = 60 → ``p[0] ≤ 0 + 60·1 = 60`` clashed with the pmin
  // floor of 62).  Hot-start callers (e.g. UC.jl's
  // ``Initial power (MW)`` field) must set ``Commitment.initial_power``
  // explicitly for the first-block constraint to honor the
  // previous-block dispatch.
  //
  // When ``initial_power`` is unset, the generator's own
  // ``Generator.initial_generation`` (the same ``t = 0⁻`` dispatch that
  // ``generation_prev`` reads in user constraints) is the fallback — but
  // ONLY at the horizon start (no predecessor stage).  A later stage /
  // phase keeps the legacy 0 here, so the horizon initial condition is
  // never re-applied mid-horizon.
  const auto [prev_stage_ptr, prev_stage_phase] =
      sc.simulation().prev_stage(stage);
  const bool horizon_start = prev_stage_ptr == nullptr;
  // The first stage of a LATER phase (#1099): its predecessor's
  // dispatch lives in another LP and generation is no state variable, so
  // there is no previous-block value here.  `initial_power` /
  // `initial_generation` describe the HORIZON start only: re-applying
  // them at an internal phase boundary forced a must-run unit whose
  // initial power exceeds the boundary block's reach into an infeasible
  // first ramp.  The first block's backward ramp rows are left out at
  // such a boundary instead (the ramp across the boundary is not
  // enforced; the horizon start is unchanged).
  const bool phase_boundary_start = prev_stage_phase != nullptr;
  const auto initial_p = commitment().initial_power.value_or(
      (horizon_start && generator_ptr != nullptr)
          ? generator_ptr->generator().initial_generation.value_or(0.0)
          : 0.0);
  const auto is_relax = commitment().relax.value_or(false)
      || sc.simulation().phase_is_continuous(stage);
  const auto is_must_run = commitment().must_run.value_or(false);
  // Ramp limits / startup-shutdown envelopes are now per-(stage, block)
  // schedules (``OptTBRealSched``), resolved block-by-block below exactly
  // like ``pmin_``.  ``has_value()`` here reports whether the field was
  // supplied at all (scalar or per-block); a scalar input resolves to the
  // same constant on every block, preserving the legacy ``OptReal``
  // behaviour byte-for-byte.  The per-block ``value_or(gen_pmax)``
  // "unset ⇒ pmax (no limit)" fallback is applied inside the loop.
  const auto has_ramp_up = chronological && ramp_up_.has_value();
  const auto has_ramp_down = chronological && ramp_down_.has_value();
  const auto has_startup_ramp = chronological && startup_ramp_.has_value();
  const auto has_shutdown_ramp = chronological && shutdown_ramp_.has_value();
  // Integrality of startup v / shutdown w (`transition_integrality`,
  // per unit, else model_options; default "auto" = binary).  See the
  // u/v/w block for the argument.
  const auto ti_mode =
      commitment()
          .transition_integrality
          .and_then([](const Name& n)
                    { return enum_from_name<TransitionIntegrality>(n); })
          .value_or(sc.options().transition_integrality());
  // The start type is exact only with binary v / w (a v = w = 1/2 tie
  // would be a stop that never happened): `continuous` does not apply to
  // a unit with minimum up times by start type.
  const auto binary_transitions =
      min_up_by_type || transition_cols_binary(ti_mode);
  // `selective` on a MIP build: continuous v / w now, the integrality
  // decided per unit once the whole LP exists
  // (`promote_selective_transitions`).  A relaxed unit / continuous phase
  // builds them like `auto` (registered, relaxed).
  const bool selective_transitions =
      transition_cols_selective(ti_mode) && !is_relax;
  const bool continuous_transitions =
      !binary_transitions && !transition_cols_selective(ti_mode);
  if ((selective_transitions || continuous_transitions) && !is_relax) {
    m_continuous_transitions_ = true;
  }
  // Integrality of the hot / warm / cold tier selectors
  // (`startup_tier_integrality`, default continuous: the tier rows are
  // an interval matrix — TU — once v / w are integral).
  const auto integer_tiers =
      commitment()
          .startup_tier_integrality
          .and_then([](const Name& n)
                    { return enum_from_name<StartupTierIntegrality>(n); })
          .value_or(sc.options().startup_tier_integrality())
      == StartupTierIntegrality::integer;

  // ── Power-based UC (`uc_formulation = "power_based"`, §4.6 of
  // docs/unit-commitment.md): chronological BLOCK stages only.  Point
  // stages already sample instantaneous power; an expandable generator
  // has no fixed P̄ for the boundary rows — both keep the energy-block
  // rows (warned once).
  const bool power_based =
      chronological
      // A Demand target (battery charge mode) always uses the
      // energy-block rows (documented; validation rejects an explicit
      // per-unit power_based there).
      && generator_ptr != nullptr
      && commitment().is_power_based(sc.options().uc_power_based())
      && power_based_applies(
          stage, point, generator_ptr->capacity_col_at(stage).has_value());

  // Prohibited operating zones: integer energy-block commitments only.
  const bool zones_on = zones_apply(sc,
                                    stage,
                                    chronological,
                                    is_relax,
                                    power_based,
                                    generator_ptr != nullptr);
  std::map<BlockUid, ZoneBlock> zone_blocks;

  // Resolve piecewise heat rate curve.
  //
  // DEPRECATED on Commitment.  Piecewise heat-rate-derived fuel cost
  // Piecewise heat-rate + fuel-cost handling is OWNED by ``GeneratorLP``
  // (source/generator_lp.cpp:272+).  ``Generator.pmax_segments`` +
  // ``Generator.heat_rate_segments`` + ``Generator.fuel`` are wired
  // there as a pure-LP convex-slack formulation that works with or
  // without a Commitment binary.  CommitmentLP intentionally
  // *DOES NOT* read those fields anymore — they were removed from
  // the Commitment struct on 2026-05-20 (commitment.hpp).

  // Emission cost is no longer wired here — `EmissionSourceLP` adds
  // the zone's `price · weight · rate` adder directly onto the
  // generator dispatch column and stamps the cap-row / allowance-pool
  // coefficients; `EmissionZoneLP` only owns the cap row (+ slack).
  // Generator dispatch + segment cost accounting here is fuel-only.

  // Resolve startup cost tiers
  const auto opt_hot_cost = commitment().hot_start_cost;
  const auto opt_warm_cost = commitment().warm_start_cost;
  const auto opt_cold_cost = commitment().cold_start_cost;
  const auto opt_hot_time = commitment().hot_start_time;
  const auto opt_cold_time = commitment().cold_start_time;
  const bool all_tiers = opt_hot_cost.has_value() && opt_warm_cost.has_value()
      && opt_cold_cost.has_value() && opt_hot_time.has_value()
      && opt_cold_time.has_value();
  // (thresholds alone serve the minimum up times by start type)
  const bool any_tier = opt_hot_cost.has_value() || opt_warm_cost.has_value()
      || opt_cold_cost.has_value()
      || (!commitment().uses_min_up_by_type()
          && (opt_hot_time.has_value() || opt_cold_time.has_value()));
  // The tier block prices starts only when every field is given and the
  // windows are ordered; otherwise the plain startup cost applies (before,
  // an incomplete or inverted tier set made every start free).
  const bool has_startup_tiers = chronological && all_tiers
      && opt_cold_time.value_or(0.0) >= opt_hot_time.value_or(0.0);
  // Fallback for an unusable tier set: `startup_cost`, else the largest
  // given tier cost (never a free start).
  const std::optional<double> tier_fallback_cost = [&] -> std::optional<double>
  {
    if (!any_tier || has_startup_tiers) {
      return std::nullopt;
    }
    double c = 0.0;
    for (const auto& t : {opt_hot_cost, opt_warm_cost, opt_cold_cost}) {
      c = std::max(c, t.value_or(0.0));
    }
    return c;
  }();
  if (chronological && any_tier && !has_startup_tiers && !tier_warned_) {
    tier_warned_ = true;
    SPDLOG_WARN(
        "Commitment '{}': startup cost tiers need hot/warm/cold_start_cost "
        "and hot/cold_start_time with cold_start_time >= hot_start_time; "
        "{} — pricing every start at {}",
        commitment().name,
        all_tiers ? "cold_start_time < hot_start_time" : "some are missing",
        startup_cost_.has_value()
            ? std::string {"startup_cost"}
            : std::format("the largest tier cost ({})",
                          tier_fallback_cost.value_or(0.0)));
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  // Operation wear coefficients (outputs only; empty when off).
  BIndexHolder<double> startup_wear;
  BIndexHolder<double> wear_a;
  BIndexHolder<double> wear_b;
  BIndexHolder<double> wear_pmin;
  commitment_reserve_wear_holders(
      wear_hour_cost_.has_value() || wear_load_cost_.has_value(),
      blocks.size(),
      wear_a,
      wear_b,
      wear_pmin);

  // ── Compute commitment periods ──
  // When commitment_period is set, binary variables (u/v/w) are created at
  // a coarser resolution.  Each period groups consecutive blocks whose
  // cumulative duration fits within commitment_period hours.
  // Default: one period per block (commitment_period not set).
  const auto cyc_step = std::span<const double>(step).first(ncyc);
  // The daily `commitment_breaks` grid (any chronological stage; the
  // unit's own list, else the planning default) replaces the period grid.
  const auto daily_breaks = chronological
      ? commitment().effective_commitment_breaks(
            stage.commitment_breaks(), sc.options().commitment_breaks())
      : std::span<const Real> {};
  const double period_hours = !daily_breaks.empty()
      ? 0.0
      : resolve_period_hours(
            commitment(), blocks, cyc_step, chronological, point, power_based);
  // Node-time grids: the daily grid, else the uniform grid of point
  // stages (default).
  const auto node_grid =
      make_node_grid(daily_breaks,
                     stage.start_hour(),
                     cycle_len,
                     cyclic,
                     point && !commitment().uses_legacy_point_grid(),
                     period_hours);

  // Period grouping (see commitment_period_layout): period_starts[k] =
  // index into blocks[] where period k begins.
  const auto layout = commitment_period_layout(blocks,
                                               ncyc,
                                               point,
                                               node_grid,
                                               period_hours,
                                               node_t,
                                               step,
                                               cyc_step,
                                               cycle_len);
  const auto& period_starts = layout.starts;
  const auto nperiods = period_starts.size();
  const auto& block_period = layout.block_period;
  const auto& period_block_uids = layout.block_uids;
  const auto& period_real = layout.real;
  const bool explicit_cells = layout.explicit_cells;
  const bool boundary_allowance = commitment().ramp_allowance_at_boundary();
  const bool wrap_merged = layout.wrap_merged;
  const auto period_scope =
      (period_hours > 0.0 || explicit_cells || node_grid.active)
      ? IntegerScope::Group
      : IntegerScope::Block;
  const auto period_domain =
      is_relax ? IntegerDomain::Relaxed : IntegerDomain::Binary;

  // ── Commitment across consecutive stages of one phase
  // (`model_options.commitment_cross_stage`, default on) ──
  // The previous stage of the SAME phase lives in this LP: its last
  // period's status is the incoming status of this stage's first period
  // (C1 links the two columns), instead of `initial_status`.  A phase
  // boundary (another LP; SDDP / cascade phases) keeps `initial_status`.
  // Only chronological, non-cyclic, energy-block stages link (cyclic
  // stages wrap onto themselves; the power-based rows keep their own
  // boundary handling).  `cross_off`: the previous stage built nothing
  // (pmax = 0 there), so the unit comes in OFF.
  const CommitmentCrossTail* cross_prev =
      (sc.options().commitment_cross_stage() && chronological && !cyclic
       && !power_based)
      ? cross_stage_prev(sc, scenario, stage)
      : nullptr;
  const bool cross_off = cross_prev != nullptr && cross_prev->off;
  const bool cross_link =
      cross_prev != nullptr && !cross_off && !cross_prev->history.empty();
  // The stage boundary inside a daily commitment cell (the boundary hour
  // is not a `commitment_breaks` hour): the last piece of the previous
  // stage and the first piece of this one are one cell, one status — no
  // start / stop at the boundary (v₀ = w₀ = 0).
  const bool cross_same_cell = cross_link
      && cross_boundary_inside_cell(daily_breaks, stage.start_hour());

  // ── Min up / down carry-over from before the horizon
  // (`initial_hours`, see Commitment::initial_carry_hours) ──
  // The first `carry_hours` hours of this stage keep the status the unit
  // has at t = 0: u = 1 (online, min up time not yet served) or u = 0
  // (offline, min down time not yet served).  Column bounds, not rows:
  // the MIP-start dive and the presolve see them directly, and a fixed u
  // with C1 also fixes v / w.  A period that STARTS inside the window is
  // fixed whole (conservative rule).  Explicit data wins: the first
  // period whose data contradicts the window ends it (warned).
  const bool initial_on = initial_u >= 0.5;
  const double carry_hours = carry_in_hours(sc, stage, cross_prev);
  bool carry_open = carry_hours > commitment_carry_tol;
  double carry_t = 0.0;  ///< stage-local start of the current period [h]
  // A period of the window that contradicts it: the reason, else empty.
  const auto carry_conflict =
      [&](size_t pstart, size_t pend, double lowb, double uppb) -> std::string
  {
    if (!initial_on) {
      if (lowb >= 0.5) {
        return "must_run / fixed_status = 1 / a long-transition ON status "
               "keeps it on";
      }
      for (size_t i = pstart; i < pend; ++i) {
        const auto it = generation_cols.find(blocks[i].uid());
        if (it != generation_cols.end()
            && lp.get_col_lowb(it->second) > commitment_carry_tol)
        {
          return std::format("Generator.pmin > 0 forces it on in block {}",
                             blocks[i].uid());
        }
      }
      return {};
    }
    if (uppb < 0.5) {
      return "fixed_status = 0 / a long-transition OFF status keeps it off";
    }
    if (is_machine_) {
      return {};  // no output that could contradict it
    }
    for (size_t i = pstart; i < pend; ++i) {
      const auto buid = blocks[i].uid();
      const auto it = generation_cols.find(buid);
      if (it == generation_cols.end()) {
        return std::format("it has no dispatch (pmax = 0) in block {}", buid);
      }
      const double ub = lp.get_col_uppb(it->second);
      if (ub <= commitment_carry_tol) {
        return std::format("pmax = 0 in block {}", buid);
      }
      const double cpmin = pmin_.optval(stage.uid(), buid).value_or(0.0);
      if (cpmin > ub + commitment_carry_tol) {
        return std::format(
            "pmax {} < Commitment.pmin {} in block {}", ub, cpmin, buid);
      }
    }
    // First block of the horizon: the ramp-up row from `initial_power`
    // (p[0] ≤ initial_power + RU·Δt with u fixed on) must reach the
    // committed floor.
    if (pstart == 0 && cross_prev == nullptr && !phase_boundary_start
        && !power_based && !sc.options().ramp_central2())
    {
      const auto buid = blocks[0].uid();
      const auto ru = ramp_up_.optval(stage.uid(), buid);
      const auto it = generation_cols.find(buid);
      if (ru.has_value() && it != generation_cols.end()) {
        const double reach = initial_p + (*ru * back_step[0]);
        const double floor =
            std::max(pmin_.optval(stage.uid(), buid).value_or(0.0),
                     lp.get_col_lowb(it->second));
        if (floor > reach + commitment_carry_tol) {
          return std::format(
              "ramp_up {} MW/h from initial_power {} MW cannot reach the "
              "pmin {} MW of block {}",
              *ru,
              initial_p,
              floor,
              buid);
        }
      }
    }
    return {};
  };

  // ── Phase A: Create u/v/w per commitment period, C1 and C3 ──
  BIndexHolder<ColIndex> ucols;  // period representative buid → u col
  BIndexHolder<ColIndex> vcols;
  BIndexHolder<ColIndex> wcols;
  BIndexHolder<RowIndex> lrows;
  BIndexHolder<RowIndex> erows;
  map_reserve(ucols, nperiods);
  map_reserve(vcols, nperiods);
  map_reserve(wcols, nperiods);
  map_reserve(lrows, nperiods);
  map_reserve(erows, nperiods);

  // Period-indexed v/w columns: avoid repeated map lookups per block in the
  // phase-B loop (each period is visited once per block in that period).
  std::vector<ColIndex> period_vcol(nperiods);
  std::vector<ColIndex> period_wcol(nperiods);

  // block_ucol / block_vcol / block_wcol map EVERY block uid → its
  // period's u / v / w column. The per-block maps feed both the
  // ramp / logic / gen-bound constraint rows and the AMPL variable
  // registry (see end of this function), so user constraints can
  // reference ``commitment("X").status`` / ``.startup`` / ``.shutdown``.
  BIndexHolder<ColIndex> block_ucol;
  BIndexHolder<ColIndex> block_vcol;
  BIndexHolder<ColIndex> block_wcol;
  map_reserve(block_ucol, blocks.size());
  map_reserve(block_vcol, blocks.size());
  map_reserve(block_wcol, blocks.size());

  ColIndex prev_ucol {};
  bool first_period = true;
  struct FirstPeriod
  {
    ColIndex ucol;
    ColIndex vcol;
    ColIndex wcol;
    BlockUid buid;
  };
  FirstPeriod cyc_first {};
  // `selective`: the continuous v / w awaiting the per-unit decision.
  std::vector<SelectiveTransition> selective_pending;

  for (size_t p = 0; p < nperiods; ++p) {
    const auto pstart = period_starts[p];
    const auto pend = (p + 1 < nperiods) ? period_starts[p + 1] : ncyc;

    // Period representative block (first block in the period)
    const auto& rep_block = blocks[pstart];
    const auto rep_buid = rep_block.uid();
    const auto ctx = make_block_context(scenario.uid(), stage.uid(), rep_buid);

    // Accumulate period duration for noload cost
    double period_duration = 0.0;
    for (size_t i = pstart; i < pend; ++i) {
      period_duration += blocks[i].duration();
    }

    // ── Create u (status) variable ──
    // Noload cost is proportional to the period duration, not block duration.
    // Use the representative block for probability/discount factors.
    const auto u_cost =
        CostHelper::block_ecost(scenario, stage, rep_block, noload)
        * (period_duration / rep_block.duration());

    // Resolve commitment bounds (fixed_status > must_run > default; a
    // declared long-transition status wins over both).
    auto [u_lowb, u_uppb] = status_bounds(
        fixed_status_.optval(stage.uid(), rep_buid), is_must_run, long_mode);
    // Min up / down carry-over (see `carry_hours` above).
    if (carry_open && carry_t < carry_hours - commitment_carry_tol) {
      if (const auto why = carry_conflict(pstart, pend, u_lowb, u_uppb);
          !why.empty())
      {
        carry_open = false;
        warn_carry_cut(stage, blocks, pstart, carry_hours - carry_t, why);
      } else if (initial_on) {
        u_lowb = 1.0;
      } else {
        u_uppb = 0.0;
      }
    }
    carry_t += period_real[p];

    const auto ucol =
        sc.add_integer_col(lp,
                           IntegerVariable::key(scenario,
                                                stage,
                                                Element::class_name,
                                                cuid,
                                                StatusName,
                                                period_scope,
                                                rep_buid),
                           SparseCol {
                               .lowb = u_lowb,
                               .uppb = u_uppb,
                               .cost = u_cost,
                               // pin scale on all three commitment vars (status
                               // u + startup v + shutdown w), not just the
                               // integer one — u is semantically binary even
                               // when LP-relaxed (--no-mip drops is_integer).
                               .pin_scale = true,
                               .class_name = cname,
                               .variable_name = StatusName,
                               .variable_uid = cuid,
                               .context = ctx,
                           },
                           period_domain,
                           period_scope,
                           rep_buid,
                           std::span<const BlockUid> {period_block_uids[p]});
    ucols[rep_buid] = ucol;

    // Block formulation (non-chronological stage): u alone, one per
    // period — no startup / shutdown columns, no logic or exclusion row.
    // Every block of the period shares it (a `commitment_cell` period
    // holds several blocks; otherwise the period is the block itself).
    if (!chronological) {
      for (const auto buid : period_block_uids[p]) {
        block_ucol[buid] = ucol;
      }
      continue;
    }

    // ── Create v (startup) and w (shutdown) variables ──
    //
    // Integrality of v / w (`transition_integrality`, see
    // transition_integrality.hpp; `binary_transitions` above).
    //
    // C1 (`u[p] - u[p-1] = v[p] - w[p]`) and C3 (`v[p] + w[p] <= 1`)
    // admit v = w = x <= 1/2 on a unit that stays on (or off), which the
    // SU·v / SD·w ramp terms (and any user row on startup / shutdown)
    // reward, so "auto" (default) declares v / w BINARY — the exact
    // three-binary model (UnitCommitment.jl's Gar1962).  "continuous"
    // keeps them in [0, 1] (smaller MIP, not exact with start / stop
    // ramps); "binary" = "auto"; "selective" builds them continuous and
    // `promote_selective_transitions` makes binary, after the whole LP
    // is assembled, the units whose v / w need it (ramp, tier, power-based,
    // min-starts or user rows, negative cost).  Binary v / w go through
    // `add_integer_col` with u's domain, so `relax`, relaxed phases and
    // `--no-mip` relax all three together.
    //
    // The rows v <= u / w <= 1 - u (`transition_status_rows`, 2026-11-25)
    // made continuous v / w exact; they were removed on 2026-11-26:
    // redundant with binary v / w, and on the CEN PCP case they left the
    // relaxed LP degenerate with a near-singular basis (CPLEX kappa 1e16+,
    // feasible LPs reported infeasible).
    //
    // Startup is a once-per-EVENT cost ($/start), NOT a
    // per-hour power cost, so it must NOT be multiplied by the block duration
    // (Δt).  Use the no-duration ``cost_factor`` (probability · discount) —
    // present-valued but face-value in magnitude.  Multiplying by
    // ``rep_block.duration()`` (as ``block_ecost`` does) would inflate it by
    // the block length. Resolve startup / shutdown cost at this period's
    // representative block (a scalar/per-stage input broadcasts to the same
    // value on every block — full back-compat with the legacy per-stage cost).
    const auto block_startup_cost =
        startup_cost_.optval(stage.uid(), rep_buid)
            .value_or(tier_fallback_cost.value_or(0.0));
    const auto block_shutdown_cost =
        shutdown_cost_.optval(stage.uid(), rep_buid).value_or(0.0);
    const auto start_wear =
        resolve_start_wear(scenario, stage, rep_buid, startup_wear);
    const auto v_cost =
        ((has_startup_tiers ? 0.0 : block_startup_cost) + start_wear)
        * cycle_weight
        * CostHelper::cost_factor(scenario.probability_factor(),
                                  stage.discount_factor());
    // Binary (`auto` / `binary`), continuous (`continuous`), or
    // continuous and pending the per-unit decision (`selective`).  Pin
    // ``scale = 1.0`` either way so the C1 coefficient invariants survive
    // Ruiz / VariableScaleMap — task #50.
    const auto add_transition_col = [&](std::string_view name,
                                        double cost) -> ColIndex
    {
      SparseCol col {
          .lowb = 0.0,
          .uppb = 1.0,
          .cost = cost,
          .is_integer = false,
          .pin_scale = true,  // semantically binary even when LP-relaxed
          .class_name = cname,
          .variable_name = name,
          .variable_uid = cuid,
          .context = ctx,
      };
      if (continuous_transitions) {
        return lp.add_col(std::move(col));
      }
      const auto key = IntegerVariable::key(scenario,
                                            stage,
                                            Element::class_name,
                                            cuid,
                                            name,
                                            period_scope,
                                            rep_buid);
      if (selective_transitions) {
        const auto idx = lp.add_col(std::move(col));
        selective_pending.push_back(SelectiveTransition {
            .col = idx,
            .key = key,
            .scope = period_scope,
            .group = rep_buid,
            .blocks = std::vector<BlockUid>(period_block_uids[p].begin(),
                                            period_block_uids[p].end()),
        });
        return idx;
      }
      return sc.add_integer_col(
          lp,
          key,
          std::move(col),
          period_domain,
          period_scope,
          rep_buid,
          std::span<const BlockUid> {period_block_uids[p]});
    };
    const auto vcol = add_transition_col(StartupName, v_cost);
    vcols[rep_buid] = vcol;
    period_vcol[p] = vcol;

    // Shutdown, like startup, is a once-per-EVENT cost ($/stop), NOT a
    // per-hour power cost — use the no-duration ``cost_factor`` so it is
    // not inflated by the block length.
    const auto w_cost = block_shutdown_cost * cycle_weight
        * CostHelper::cost_factor(scenario.probability_factor(),
                                  stage.discount_factor());
    // Shutdown ``w`` — same shape and integrality as startup.
    const auto wcol = add_transition_col(ShutdownName, w_cost);
    wcols[rep_buid] = wcol;
    period_wcol[p] = wcol;

    // Fan the u / v / w columns out across every block in this period
    // so per-block constraint rows and AMPL accessors can resolve them.
    for (const auto buid : period_block_uids[p]) {
      block_ucol[buid] = ucol;
      block_vcol[buid] = vcol;
      block_wcol[buid] = wcol;
    }

    // ── C1: Logic transition (per period) ──
    // u[p] - u[p-1] - v[p] + w[p] = 0
    // For first period: u[0] - v[0] + w[0] = initial_status (rounded)
    // (cyclic: u[0] - u[P-1] - v[0] + w[0] = 0, added after the loop)
    if (cyclic && first_period) {
      cyc_first = {.ucol = ucol, .vcol = vcol, .wcol = wcol, .buid = rep_buid};
    } else {
      auto row =
          SparseRow {
              .pin_scale = true,  // pure commitment logic
              .class_name = cname,
              .constraint_name = LogicName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .equal((first_period && cross_prev == nullptr) ? initial_u : 0.0);
      row[ucol] = 1.0;
      if (!first_period) {
        row[prev_ucol] = -1.0;
      } else if (cross_link) {
        row[cross_prev->history.back().ucol] = -1.0;
      }
      row[vcol] = -1.0;
      row[wcol] = 1.0;
      lrows[rep_buid] = lp.add_row(std::move(row));
    }

    if (first_period && cross_same_cell) {
      lp.set_col_uppb(vcol, 0.0);
      lp.set_col_uppb(wcol, 0.0);
    }

    // ── C3: Exclusion (per period): v[p] + w[p] <= 1 ──
    {
      auto row =
          SparseRow {
              .pin_scale = true,  // pure commitment logic
              .class_name = cname,
              .constraint_name = ExclusionName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .less_equal(1.0);
      row[vcol] = 1.0;
      row[wcol] = 1.0;
      erows[rep_buid] = lp.add_row(std::move(row));
    }

    prev_ucol = ucol;
    first_period = false;
  }
  if (cyclic) {
    // wrapped transition of the first period: u[0] − u[P−1] = v[0] − w[0]
    auto row =
        SparseRow {
            .class_name = cname,
            .constraint_name = LogicName,
            .variable_uid = cuid,
            .context =
                make_block_context(scenario.uid(), stage.uid(), cyc_first.buid),
        }
            .equal(0.0);
    if (prev_ucol != cyc_first.ucol) {
      row[cyc_first.ucol] = 1.0;
      row[prev_ucol] = -1.0;
    }
    row[cyc_first.vcol] = -1.0;
    row[cyc_first.wcol] = 1.0;
    lrows[cyc_first.buid] = lp.add_row(std::move(row));
    // Daily grid: the first and last periods are the two pieces of the
    // cell straddling the period start — one cell, one status, so no
    // start / stop at the wrap (u[0] = u[P−1]).
    if (wrap_merged) {
      lp.set_col_uppb(cyc_first.vcol, 0.0);
      lp.set_col_uppb(cyc_first.wcol, 0.0);
    }
  }

  add_status_sum_rows(sc, scenario, stage, lp, block_ucol);

  // `selective`: hand the continuous v / w to the post-assembly pass
  // (rebuilds of the cell overwrite the entry).
  if (selective_pending.empty()) {
    m_selective_pending_.erase(st_key);
  } else {
    m_selective_pending_[st_key] = std::move(selective_pending);
  }

  // `commitment_cross_stage`: what this stage leaves to the next stage
  // of the phase — the trailing periods a min up / down window starting
  // in them can still carry over (and those inherited from linked
  // earlier stages), and the last block's dispatch / status for the
  // ramps.
  if (chronological && !cyclic) {
    // The start tiers look back cold_start_time hours for a shutdown
    // (#1214): keep that much history too.
    const double window = std::max(
        {drops("min_up_time")
             ? 0.0
             : commitment().longest_min_up_time().value_or(0.0),
         drops("min_down_time") ? 0.0
                                : commitment().min_down_time.value_or(0.0),
         has_startup_tiers || min_up_by_type ? opt_cold_time.value_or(0.0)
                                             : 0.0});
    // Hours before this stage since the last restart point: none at a
    // restart (this stage starts from initial_status), the linked
    // predecessor's count when linked, unknown after an OFF stage.
    const std::optional<double> since_restart_in =
        commitment_lp_hours_since_restart(cross_prev, cross_link);
    cross_tails_[st_key] = make_cross_tail(cross_link ? cross_prev : nullptr,
                                           blocks,
                                           stage.uid(),
                                           period_starts,
                                           period_real,
                                           ucols,
                                           period_vcol,
                                           period_wcol,
                                           generation_cols,
                                           block_ucol,
                                           window,
                                           since_restart_in);
    // What is left of the carry-over window past this stage's end.
    cross_tails_[st_key].carry_left =
        carry_open ? std::max(0.0, carry_hours - carry_t) : 0.0;
  }

  // ── Phase B: Per-block constraints (C2, ramp, emission, segments) ──
  // Each block references its period's u column via block_ucol.
  BIndexHolder<RowIndex> gurows;
  BIndexHolder<RowIndex> glrows;
  BIndexHolder<RowIndex> rurows;
  BIndexHolder<RowIndex> rdrows;
  map_reserve(gurows, blocks.size());
  map_reserve(glrows, blocks.size());
  map_reserve(rurows, blocks.size());
  map_reserve(rdrows, blocks.size());

  ColIndex prev_gcol {};
  ColIndex prev_block_ucol {};
  bool first_block = true;

  // `ramp_formula = central2`: the ramp rows are built after the block
  // loop from the whole node grid (they need P_{k+1}).
  // Point-sampled stages default to central2 (a derivative at the node).
  const bool ramp_central2 = chronological && sc.options().ramp_central2();
  struct RampNode
  {
    BlockUid buid;
    ColIndex gcol;
    ColIndex ucol;
    ColIndex vcol;
    ColIndex wcol;
    double time;  ///< node time [h] (real)
    double gen_pmax;
  };
  std::vector<RampNode> ramp_nodes;
  double node_clock = 0.0;  ///< real-time start of the current block

  // Cyclic backward ramps: the first block reaches back to the last
  // block of the cycle.
  if (cyclic && !ramp_central2 && ncyc >= 2) {
    const auto last_buid = blocks[ncyc - 1].uid();
    if (const auto it = generation_cols.find(last_buid);
        it != generation_cols.end())
    {
      prev_gcol = it->second;
      prev_block_ucol = block_ucol.at(last_buid);
      first_block = false;
    }
  }
  // `commitment_cross_stage`: the first block's backward ramps reach back
  // to the last block of the previous stage of the phase (block stages;
  // point stages keep the stage-local node grid).  A unit that came in
  // OFF (no dispatch at the previous stage) ramps from 0 with u = 0.
  if (cross_link && !ramp_central2 && !point && cross_prev->last_gcol) {
    prev_gcol = *cross_prev->last_gcol;
    prev_block_ucol = cross_prev->last_ucol;
    first_block = false;
  }
  const double ramp_init_p = cross_off ? 0.0 : initial_p;
  const double ramp_init_u = cross_off ? 0.0 : initial_u;

  for (size_t bidx = 0; bidx < blocks.size(); ++bidx) {
    const auto& block = blocks[bidx];
    const auto buid = block.uid();
    const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);

    const auto gcol_it = generation_cols.find(buid);
    if (gcol_it == generation_cols.end()) {
      continue;
    }
    const auto gcol = gcol_it->second;
    const auto ucol = block_ucol.at(buid);

    // Look up period's v/w for ramp constraints via period-indexed cache
    // (avoids two map .at() lookups per block).
    const auto pidx = block_period[bidx];
    const auto vcol = period_vcol[pidx];
    const auto wcol = period_wcol[pidx];
    // SU / SD allowance: at a period boundary only (default,
    // ramp_allowance = "boundary") or on every block of the period
    // ("period")
    const bool period_first =
        !boundary_allowance || bidx == period_starts[pidx];

    const auto explicit_pmin = pmin_.optval(stage.uid(), buid);
    // The C2 big-M, the ramp / startup-ramp defaults, the operation wear
    // span and the central-difference ramp nodes stamp Pmax into a
    // matrix coefficient: it must be finite.  A gated column WITHOUT a
    // finite bound is accepted only when nothing uses the gate (no
    // conditional pmin, ramps, wear, start / no-load costs, power-based
    // rows): then `p <= inf*u` is vacuous and the C2 row is omitted.
    // This is the always-synthesised `uc_<bat>_gen` of a battery with no
    // power rating, whose relaxed u only exists for UserConstraint
    // references.  Anything else fails the build (field pmax).
    const auto opt_gen_pmax =
        gate_pmax_or_vacuous(lp,
                             scenario,
                             stage,
                             gcol,
                             buid,
                             target_name,
                             power_based || explicit_pmin.value_or(0.0) > 0.0);
    const bool vacuous_gate = !opt_gen_pmax.has_value();
    // vacuous gate: no row below reads gen_pmax
    const double gen_pmax = opt_gen_pmax.value_or(0.0);
    // ── Resolve commitment-conditional pmin ──
    // ``Commitment.pmin`` is the per-unit min stable level when
    // committed (PLEXOS ``Generator.Min Stable Level`` semantics).
    // It is INDEPENDENT from ``Generator.pmin``, the always-on hard
    // floor that lives on the gen column's ``lowb``.  Both bounds
    // remain in force; the LP enforces:
    //   gen ≥ Generator.pmin                  (always, col bound)
    //   gen ≥ Commitment.pmin × u             (conditional, row below)
    // CommitmentLP must NOT modify ``Generator.pmin`` (the col
    // ``lowb``) — that's the user's territory; only adds its own
    // u-linked row.
    //
    // When ``Commitment.pmin`` is unset (legacy JSON written before
    // the field existed), fall back on reading the col ``lowb`` so
    // round-trip compatibility is preserved.  Legal as long as
    // ``Generator.pmin ≤ Commitment.pmin``; values that violate
    // that order are a user error (the LP still solves but the
    // conditional pmin is irrelevant — dominated by the always-on
    // floor).
    const auto gen_pmin =
        explicit_pmin.has_value() ? *explicit_pmin : lp.get_col_lowb(gcol);

    // ── C2: Generation upper bound: p - Pmax*u <= 0 ──
    //
    // ``Generator.pmin`` (the gen col ``lowb``) is left untouched —
    // it is an independent always-on floor, distinct from the
    // commitment-conditional ``Commitment.pmin`` applied via the
    // C2 row below.  Users wanting a purely-conditional pmin set
    // ``Generator.pmin = 0`` and ``Commitment.pmin = desired floor``.

    if (!power_based && !vacuous_gate) {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = GenUpperName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .less_equal(0.0);
      row[gcol] = 1.0;
      row[ucol] = -gen_pmax;
      gurows[buid] = lp.add_row(std::move(row));
    }

    add_operation_wear(lp,
                       scenario,
                       stage,
                       block,
                       {
                           .ucol = ucol,
                           .gcol = gcol,
                           .pmin = gen_pmin,
                           .pmax = gen_pmax,
                       },
                       wear_a,
                       wear_b,
                       wear_pmin);

    // ── C2: Generation lower bound: p - Pmin*u >= 0 ──
    // (power_based: PB1–PB4 bound the boundary powers instead)
    if (!power_based) {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = GenLowerName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .greater_equal(0.0);
      row[gcol] = 1.0;
      row[ucol] = -gen_pmin;
      glrows[buid] = lp.add_row(std::move(row));
    }

    // ── Prohibited zones: the output lies in one allowed band ──
    if (zones_on && !vacuous_gate) {
      add_zone_block(sc,
                     scenario,
                     stage,
                     lp,
                     buid,
                     {gcol, ucol},
                     {gen_pmin, gen_pmax},
                     zone_blocks);
    }

    if (ramp_central2) {
      const double real_dt = stage.real_duration(block);
      ramp_nodes.push_back({
          .buid = buid,
          .gcol = gcol,
          .ucol = ucol,
          .vcol = vcol,
          .wcol = wcol,
          .time = block.time().value_or(node_clock + (0.5 * real_dt)),
          .gen_pmax = gen_pmax,
      });
      node_clock += real_dt;
    }

    // No previous-block value at an internal phase boundary (see
    // `phase_boundary_start`): no backward ramp rows for this block.
    const bool no_prev_value = first_block && phase_boundary_start;

    // ── C4: Ramp up: p[t] - p[t-1] ≤ RU·u[t-1] + SU·v[t] ──
    if (!power_based && !ramp_central2 && !no_prev_value
        && (has_ramp_up || has_startup_ramp))
    {
      // Per-block resolution mirrors ``pmin_`` above: ``optval`` returns
      // the scheduled rate at this (stage, block), or nullopt for unset
      // blocks → ``value_or(gen_pmax)`` keeps the legacy "no limit ⇒
      // pmax" semantics.  A scalar JSON input resolves to the same value
      // on every block.
      const auto ru = ramp_up_.optval(stage.uid(), buid).value_or(gen_pmax)
          * back_step[bidx];
      const auto su =
          startup_ramp_.optval(stage.uid(), buid).value_or(gen_pmax);

      // First block uses ``initial_p`` as ``p_prev`` and ``initial_u``
      // as ``u_prev``; subsequent blocks reach back to ``prev_gcol``
      // / ``prev_block_ucol`` for the same quantities.  Without
      // ``initial_p`` on the RHS, hot-start gens with ``ramp_up <
      // pmin`` (e.g. RTS-GMLC ``216_STEAM_1``) go infeasible on the
      // first block.  The start term stays the v[0] column there:
      // ``p[0] − SU·v[0] ≤ initial_p + RU·initial_u`` (the former
      // constant ``SU·(1 − initial_u)`` is the same for an integral
      // v[0] but looser in the LP relaxation).
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = RampUpName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .less_equal(first_block ? ramp_init_p + (ru * ramp_init_u) : 0.0);
      row[gcol] = 1.0;
      if (!first_block) {
        row[prev_gcol] = -1.0;
        row[prev_block_ucol] = -ru;
      }
      if (period_first) {
        row[vcol] = -su;
      }
      rurows[buid] = lp.add_row(std::move(row));
    }

    // ── C5: Ramp down: p[t-1] - p[t] ≤ RD·u[t] + SD·w[t] ──
    if (!power_based && !ramp_central2 && !no_prev_value
        && (has_ramp_down || has_shutdown_ramp))
    {
      // Per-block resolution, mirroring the ramp-up branch / ``pmin_``.
      const auto rd = ramp_down_.optval(stage.uid(), buid).value_or(gen_pmax)
          * back_step[bidx];
      const auto sd =
          shutdown_ramp_.optval(stage.uid(), buid).value_or(gen_pmax);

      // First block: ``p_prev`` is the constant ``initial_p`` (moved to
      // the RHS), but ``u[t]`` / ``w[t]`` stay the block's own columns —
      // ``initial_p − p[0] ≤ RD·u[0] + SD·w[0]``.  Replacing them by
      // constants from ``initial_u`` (the former form,
      // ``initial_p − p[0] ≤ RD·initial_u + SD·(1 − initial_u)``)
      // dropped the shutdown term for a unit that starts online, so it
      // could not shut down in block 1 unless ``initial_p ≤ RD``
      // (RTS-GMLC: 313_CC_1 at 170 MW with RD 82.8 was forced on).
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = RampDownName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .less_equal(first_block ? -ramp_init_p : 0.0);
      row[gcol] = -1.0;
      if (!first_block) {
        row[prev_gcol] = 1.0;
      }
      row[ucol] = -rd;
      if (period_first) {
        row[wcol] = -sd;
      }
      rdrows[buid] = lp.add_row(std::move(row));
    }

    // Piecewise heat rate curve — NO LONGER built here.  ``GeneratorLP``
    // owns the piecewise dispatch-cost formulation via convex slack
    // columns (source/generator_lp.cpp:272+).  See the deprecation
    // warning at the top of this function for migration guidance.
    // The legacy Commitment.pmax_segments / heat_rate_segments fields
    // are still parsed for back-compat but no longer wired into the
    // LP from CommitmentLP — preventing double-counting if both the
    // legacy Commitment-side and new Generator-side fields are
    // populated.

    prev_block_ucol = ucol;
    prev_gcol = gcol;
    first_block = false;
  }

  // ── C4/C5 (central2): −RD·u_k − SD/h_k·w_k ≤ P'(t_k) ≤ RU·u_k + SU/h_k·v_k
  //
  // P'(t_k) on the non-uniform node grid (PROVISIONAL, see
  // ModelOptions::ramp_formula):
  //   interior  [h₋²P_{k+1} − h₊²P_{k−1} + (h₊² − h₋²)P_k] / (h₊h₋(h₊+h₋))
  //   first     (P_1 − P_0) / (t_1 − t_0)          (forward, 1st order)
  //   last      (P_N − P_{N−1}) / (t_N − t_{N−1})  (backward, 1st order)
  // With `ramp_wrap` the end nodes use the central formula with the
  // neighbour across the period end (t ± period).  The startup /
  // shutdown allowances SU / SD [MW] are spread over the node's step h_k
  // (h₋, or h₊ at the first node).
  if (!power_based && ramp_central2 && ramp_nodes.size() >= 2
      && (has_ramp_up || has_startup_ramp || has_ramp_down
          || has_shutdown_ramp))
  {
    const auto n = ramp_nodes.size();
    const double period = stage.period_hours().value_or(node_clock);
    const bool wrap = (sc.options().ramp_wrap() || cyclic) && n >= 3;
    for (size_t k = 0; k < n; ++k) {
      const auto& nd = ramp_nodes[k];
      // (column, coefficient) of the derivative stencil
      std::vector<std::pair<ColIndex, double>> stencil;
      double h_k = 0.0;
      // the later neighbour of the stencil and its P coefficient: a
      // start / stop in (t_k, t_next] moves P_next by up to SU / SD,
      // so its v / w gets the same allowance here (needed once v ≤ u,
      // w ≤ 1 − u close the fractional v = w loophole)
      const RampNode* next_nd = nullptr;
      // the earlier stencil node: the own v / w allowance applies only
      // when the stencil crosses into this node's commitment cell
      const RampNode* prev_nd = nullptr;
      double c_next = 0.0;
      const bool first = (k == 0);
      const bool last = (k + 1 == n);
      if ((first || last) && !wrap) {
        const auto& a = ramp_nodes[first ? 0 : k - 1];
        const auto& b = ramp_nodes[first ? 1 : k];
        h_k = b.time - a.time;
        stencil = {{b.gcol, 1.0 / h_k}, {a.gcol, -1.0 / h_k}};
        if (first) {
          next_nd = &b;
          c_next = 1.0 / h_k;
        } else {
          prev_nd = &a;
        }
      } else {
        const auto& prv = ramp_nodes[first ? n - 1 : k - 1];
        const auto& nxt = ramp_nodes[last ? 0 : k + 1];
        const double hm = nd.time - prv.time + (first ? period : 0.0);
        const double hp = nxt.time - nd.time + (last ? period : 0.0);
        const double den = hp * hm * (hp + hm);
        h_k = hm;
        stencil = {
            {nxt.gcol, (hm * hm) / den},
            {prv.gcol, -(hp * hp) / den},
            {nd.gcol, ((hp * hp) - (hm * hm)) / den},
        };
        next_nd = &nxt;
        prev_nd = &prv;
        c_next = (hm * hm) / den;
      }
      const auto ctx = make_block_context(scenario.uid(), stage.uid(), nd.buid);
      if (has_ramp_up || has_startup_ramp) {
        const auto ru =
            ramp_up_.optval(stage.uid(), nd.buid).value_or(nd.gen_pmax);
        const auto su =
            startup_ramp_.optval(stage.uid(), nd.buid).value_or(nd.gen_pmax);
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = RampUpName,
                .variable_uid = cuid,
                .context = ctx,
            }
                .less_equal(0.0);
        // scaled by h_k: no 1/h coefficients
        for (const auto& [col, c] : stencil) {
          row[col] += c * h_k;
        }
        row[nd.ucol] += -ru * h_k;
        if (!boundary_allowance || prev_nd == nullptr
            || prev_nd->vcol != nd.vcol)
        {
          row[nd.vcol] += -su;
        }
        if (next_nd != nullptr && next_nd->vcol != nd.vcol) {
          row[next_nd->vcol] += -su * c_next * h_k;
        }
        rurows[nd.buid] = lp.add_row(std::move(row));
      }
      if (has_ramp_down || has_shutdown_ramp) {
        const auto rd =
            ramp_down_.optval(stage.uid(), nd.buid).value_or(nd.gen_pmax);
        const auto sd =
            shutdown_ramp_.optval(stage.uid(), nd.buid).value_or(nd.gen_pmax);
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = RampDownName,
                .variable_uid = cuid,
                .context = ctx,
            }
                .less_equal(0.0);
        for (const auto& [col, c] : stencil) {
          row[col] += -c * h_k;
        }
        row[nd.ucol] += -rd * h_k;
        if (!boundary_allowance || prev_nd == nullptr
            || prev_nd->wcol != nd.wcol)
        {
          row[nd.wcol] += -sd;
        }
        if (next_nd != nullptr && next_nd->wcol != nd.wcol) {
          row[next_nd->wcol] += -sd * c_next * h_k;
        }
        rdrows[nd.buid] = lp.add_row(std::move(row));
      }
    }
  }

  // ── Reserve + ramp over the delivery time (reserve_ramp_minutes) ──
  // (power_based: from PB5 / PB6, in add_power_based; central2 rows have
  // no single step and are rejected by validate_planning)
  if (commitment().reserve_ramp_minutes && !power_based && !ramp_central2) {
    std::vector<RampBlock> ramp_blocks;
    ramp_blocks.reserve(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
      const auto buid = blocks[i].uid();
      const auto up = rurows.find(buid);
      const auto down = rdrows.find(buid);
      const auto pidx = block_period[i];
      ramp_blocks.push_back({
          .buid = buid,
          .up = up != rurows.end() ? std::optional {up->second} : std::nullopt,
          .down = down != rdrows.end() ? std::optional {down->second}
                                       : std::nullopt,
          .step = back_step[i],
          .start_col = i == period_starts[pidx]
              ? std::optional {period_vcol[pidx]}
              : std::nullopt,
      });
    }
    add_reserve_ramp_rows(sc, scenario, stage, lp, ramp_blocks);
  }

  // ── u-gate piecewise heat-rate kink rows ──
  //
  // ``GeneratorLP::add_to_lp`` emits the per-segment piecewise kink
  // rows as
  //
  //     p − δ_k ≤ pmax_segs[k-1]               (constant RHS)
  //
  // independent of any Commitment.  For a renewable-only Generator
  // (no Commitment) that is correct: the breakpoint is a physical
  // capacity threshold.  For a Generator gated by a Commitment, the
  // constant breakpoint over-relaxes the LP — with fractional ``u``
  // the dispatch ``p`` can still climb to ``pmax × u`` (from the
  // C2 upper row) and pay only marginal-segment cost, even though
  // physically the gen is "half on" and shouldn't have access to
  // the cheap segments at full width.  The pre-``refactor(commitment)``
  // code put piecewise on Commitment and explicitly gated each
  // segment by ``u``; the refactor moved piecewise to Generator and
  // dropped that gating, producing a looser LP-relax that drives
  // fractional ``u`` in cases where the integer optimum has ``u=1``
  // (22 UC.jl golden / real-case tests broke).
  //
  // Retro-fit: change every kink row from
  //
  //     p − δ_k ≤ pmax_segs[k-1]
  //
  // to
  //
  //     p − δ_k − pmax_segs[k-1] · u ≤ 0
  //
  // i.e. add the ``-pmax_segs[k-1]`` coefficient on ``ucol`` and
  // reset RHS to 0.  At ``u=1`` the row is algebraically identical
  // (renewable-only case unaffected because no Commitment runs
  // this block).  At ``u<1`` the segment becomes proportionally
  // tighter, restoring the pre-refactor LP-relax behaviour.
  // power_based: the generation column is the trapezoid energy, which is
  // positive in start-up / shut-down blocks with u = 0 — keep the constant
  // breakpoints there.
  if (!power_based && generator_ptr != nullptr) {
    gate_heat_rate_kinks(*generator_ptr, st_key, block_ucol, lp);
  }

  // ── Reserve-UC integration ──
  // Gate this generator's reserve headroom rows with u (same rows on the
  // chronological and block formulations, see
  // gate_reserve_provisions_by_status).  The
  // down-reserve floor is the committed minimum: ``Commitment.pmin``
  // when set (the documented pattern is ``Generator.pmin = 0`` plus a
  // conditional ``Commitment.pmin``), never below the always-on
  // ``Generator.pmin`` stored as the row's lowb.
  if (!block_ucol.empty() && generator_ptr != nullptr) {
    gate_reserve_provisions_by_status(
        sc,
        scenario,
        stage,
        lp,
        generator_index_,
        block_ucol,
        generation_cols,
        generator_ptr->capacity_col_at(stage),
        [&](BlockUid buid, double gen_floor)
        {
          return std::max(gen_floor,
                          pmin_.optval(stage.uid(), buid).value_or(gen_floor));
        });
  }
  // Reserve headroom inside the selected band (after the gating above).
  if (zones_on && generator_ptr != nullptr) {
    add_zone_reserve_rows(sc,
                          scenario,
                          stage,
                          lp,
                          generator_ptr->capacity_col_at(stage),
                          zone_blocks);
  }

  if (power_based) {
    add_power_based(sc,
                    scenario,
                    stage,
                    lp,
                    generation_cols,
                    block_period,
                    period_starts,
                    period_real,
                    ucols,
                    period_vcol,
                    period_wcol,
                    cyclic,
                    initial_u,
                    horizon_start);
  }

  // Inertia/Reserve u_commit linkage: NOT done here.  Architectural
  // principle (consumer pulls from owner): each provision LP class
  // (ReserveProvisionLP, InertiaProvisionLP) should look up its
  // generator's CommitmentLP and integrate the u_commit linkage in
  // its OWN add_to_lp — keeps the responsibility close to the
  // provision construction and avoids concentrating cross-class
  // knowledge inside CommitmentLP.  This requires reordering
  // ``collections_t`` so CommitmentLP precedes the provision LPs
  // (so u_commit columns exist when consumers look them up).
  //
  // The reserve-headroom gating above (urmax × u, drmax × u, the
  // urmin/drmin × u floors) is pushed from here via
  // gate_reserve_provisions_by_status.  Same for the Battery
  // pmin_charge/discharge gating in ConverterLP — Battery LP should
  // pull from Converter LP rather than have Converter own the
  // binaries.

  // ── C6 / C7: Min up / down time (at period level; see
  // add_min_up_down_rows) ──
  // (times by start type: add_min_up_by_type_rows, after the type columns)
  const auto min_up_hours = drops("min_up_time") || min_up_by_type
      ? 0.0
      : commitment().longest_min_up_time().value_or(0.0);
  const auto min_down_hours =
      drops("min_down_time") ? 0.0 : commitment().min_down_time.value_or(0.0);
  add_min_up_down_rows(scenario,
                       stage,
                       lp,
                       period_starts,
                       period_real,
                       ucols,
                       vcols,
                       wcols,
                       cyclic,
                       min_up_hours,
                       min_down_hours);

  // ── C6/C7 across the stage boundary (`commitment_cross_stage`) ──
  // A start (stop) in a period of an earlier linked stage whose min up
  // (down) window runs past that stage's end: the window continues over
  // this stage's periods.  The earlier stage kept the truncated row
  // (valid: the window's first periods are all on / off); this row is
  // the window up to this stage's end (cut again there when the window
  // is longer still, the next stage adds the rest).
  if (cross_link) {
    std::vector<ColIndex> stage_ucols;
    stage_ucols.reserve(nperiods);
    for (const auto pstart : period_starts) {
      stage_ucols.push_back(ucols.at(blocks[pstart].uid()));
    }
    for (const bool up : {true, false}) {
      add_cross_min_windows(
          lp,
          cross_prev->history,
          stage_ucols,
          period_real,
          up ? min_up_hours : min_down_hours,
          up,
          SparseRow {
              .class_name = cname,
              .constraint_name = up ? MinUpCrossName : MinDownCrossName,
              .variable_uid = cuid,
          },
          scenario.uid(),
          stage.uid());
    }
  }

  // ── C8/C9/C10: Hot/warm/cold startup cost tiers (per period) ──
  // When all tier parameters are defined, create per-period tier variables
  // y_hot, y_warm, y_cold with constraints:
  //   C8: v[p] = y_hot[p] + y_warm[p] + y_cold[p]  (type selection)
  //   C9: y_hot[p] ≤ Σ w[q] for q in hot window    (recent shutdown)
  //   C10: y_warm[p] ≤ Σ w[q] for q in warm window  (medium offline)
  //   cold start is the residual via C8.
  // Minimum up times by start type use the same columns (at zero cost
  // without the tier costs) and add the rows that make the type exact.
  if ((has_startup_tiers || min_up_by_type) && !vcols.empty() && !wcols.empty())
  {
    const auto hot_cost = has_startup_tiers ? *opt_hot_cost : 0.0;
    const auto warm_cost = has_startup_tiers ? *opt_warm_cost : 0.0;
    const auto cold_cost = has_startup_tiers ? *opt_cold_cost : 0.0;
    const auto hot_time = *opt_hot_time;
    const auto cold_time = *opt_cold_time;

    // `has_startup_tiers` already requires cold_time >= hot_time; an
    // inverted set takes the warned flat-cost fallback above and skips
    // only this block.  Never `return` from here: the max/min-starts
    // rows, fast-start registration and the PAMPL variables below must
    // still be emitted.
    const auto initial_hours_offline = (initial_u < 0.5)
        ? std::abs(commitment().initial_hours.value_or(1e6))
        : 0.0;
    // `commitment_cross_stage` (#1214): the initial offline time
    // is the state at the last restart point (the horizon start, or a
    // stage that started from initial_status).  A linked stage reaches it
    // after `before_stage` hours of earlier linked stages; after a stage
    // spent OFF the offline time is unknown, the start is priced by the
    // in-window shutdowns only (cold otherwise).
    const std::optional<double> before_stage =
        commitment_lp_hours_since_restart(cross_prev, cross_link);
    // Earlier linked periods, most recent first: a start early in the
    // stage looks back past the boundary for a shutdown (a 3 h outage
    // across midnight is a hot start, as in one stage).
    std::vector<const CommitmentCrossPeriod*> cross_back;
    if (cross_link && !cyclic) {
      for (const auto& h : cross_prev->history | std::views::reverse) {
        cross_back.push_back(&h);
      }
    }

    const auto& pdur = period_real;

    BIndexHolder<ColIndex> hcols;
    BIndexHolder<ColIndex> wmcols;
    BIndexHolder<ColIndex> ccols;
    BIndexHolder<RowIndex> st_rows;
    BIndexHolder<RowIndex> hr_rows;
    BIndexHolder<RowIndex> wr_rows;
    map_reserve(hcols, nperiods);
    map_reserve(wmcols, nperiods);
    map_reserve(ccols, nperiods);
    map_reserve(st_rows, nperiods);
    map_reserve(hr_rows, nperiods);
    map_reserve(wr_rows, nperiods);

    for (size_t p = 0; p < nperiods; ++p) {
      const auto& rep_block = blocks[period_starts[p]];
      const auto rep_buid = rep_block.uid();
      const auto vcol_it = vcols.find(rep_buid);
      if (vcol_it == vcols.end()) {
        continue;
      }

      const auto bctx =
          make_block_context(scenario.uid(), stage.uid(), rep_buid);
      // Start-up tier costs (hot/warm/cold) are once-per-EVENT costs
      // ($/start), NOT per-hour power costs — exactly like the plain
      // startup ``v`` above, they must NOT be multiplied by the block
      // duration (Δt).  Use the no-duration ``cost_factor`` (probability ·
      // discount).  When ``has_startup_tiers`` is set these tiers carry the
      // ENTIRE startup cost (``v_cost`` is forced to 0), so a
      // ``block_ecost`` here would re-introduce the exact Δt inflation the
      // ``v``/``w`` fix removed — guarded by the
      // "Startup TIERS are per-EVENT costs" regression test in
      // ``test/source/test_commitment.cpp``.
      const auto tier_factor = cycle_weight
          * CostHelper::cost_factor(scenario.probability_factor(),
                                    stage.discount_factor());

      // Tier-column scope / domain / blocks reuse the values computed
      // once for the u/v/w loop above (`period_scope`, `period_domain`,
      // `period_block_uids[p]`).
      const auto tier_blocks_span =
          std::span<const BlockUid> {period_block_uids[p]};

      // Tier selectors: continuous by default (with v / w integral the
      // tier rows — Σ y = v plus the cumulative offline-window rows — are
      // an interval matrix, hence TU, so optimal vertices are integral);
      // `startup_tier_integrality = integer` registers them as binaries
      // through the IntegerVariable registry like u.
      const auto add_tier_col = [&](std::string_view name,
                                    double cost) -> ColIndex
      {
        SparseCol col {
            .lowb = 0.0,
            .uppb = 1.0,
            .cost = cost,
            .pin_scale = true,  // semantically binary tier selector
            .class_name = cname,
            .variable_name = name,
            .variable_uid = cuid,
            .context = bctx,
        };
        if (!integer_tiers) {
          return lp.add_col(std::move(col));
        }
        return sc.add_integer_col(lp,
                                  IntegerVariable::key(scenario,
                                                       stage,
                                                       Element::class_name,
                                                       cuid,
                                                       name,
                                                       period_scope,
                                                       rep_buid),
                                  std::move(col),
                                  period_domain,
                                  period_scope,
                                  rep_buid,
                                  tier_blocks_span);
      };

      // Create tier variables with their respective costs (continuous,
      // or registry integers — see `add_tier_col`).  Per-event cost stays
      // no-Δt (see comment above).
      const auto h_cost = hot_cost * tier_factor;
      const auto hcol = add_tier_col(HotStartName, h_cost);
      hcols[rep_buid] = hcol;

      const auto wm_cost = warm_cost * tier_factor;
      const auto wmcol = add_tier_col(WarmStartName, wm_cost);
      wmcols[rep_buid] = wmcol;

      const auto c_cost = cold_cost * tier_factor;
      const auto ccol = add_tier_col(ColdStartName, c_cost);
      ccols[rep_buid] = ccol;

      // C8: v[p] - y_hot[p] - y_warm[p] - y_cold[p] = 0
      {
        auto row =
            SparseRow {
                .pin_scale = true,  // pure commitment logic
                .class_name = cname,
                .constraint_name = StartupTypeName,
                .variable_uid = cuid,
                .context = bctx,
            }
                .equal(0.0);
        row[vcol_it->second] = 1.0;
        row[hcol] = -1.0;
        row[wmcol] = -1.0;
        row[ccol] = -1.0;
        st_rows[rep_buid] = lp.add_row(std::move(row));
      }

      // Offline time at p if the unit has stayed off since before the
      // horizon: the in-horizon time before p plus the initial offline
      // hours.  It prices a start whose look-back window reaches the
      // horizon start (in particular the FIRST block, where the in-horizon
      // window is empty): before, the initial offline time was only
      // consulted while p < hot_periods, which is never true at p = 0, so
      // a first-block start was always priced cold.
      double t_before_p = 0.0;
      for (size_t q = 0; q < p; ++q) {
        t_before_p += pdur[q];
      }
      const bool initially_off = initial_u < 0.5 && before_stage.has_value();
      const double offline_since_initial = initially_off
          ? t_before_p + before_stage.value_or(0.0) + initial_hours_offline
          : 0.0;

      // A shutdown in period q (w[q] = 1: off from the start of q) leaves
      // the unit offline D(q) = Σ pdur[q .. p-1] hours when it starts at
      // p.  The tiers use the same strict thresholds as the initial-
      // offline relaxation below: hot when D < hot_time, warm when
      // hot_time ≤ D < cold_time, cold otherwise.  So the hot window
      // holds the shutdown periods with D < hot_time, the cold-time
      // window those with D < cold_time, and the warm window their
      // difference.  A shutdown whose D reaches a threshold exactly
      // belongs to the next tier.  Cyclic stages wrap (at most the other
      // P − 1 periods).
      const auto back = [&](size_t s) { return (p + nperiods - s) % nperiods; };
      const size_t max_back = cyclic ? nperiods - 1 : p;
      // Look-back s = 1 .. max_back are this stage's periods; past them
      // (`commitment_cross_stage`) the linked earlier periods.
      const size_t max_look = max_back + cross_back.size();
      const auto look_hours = [&](size_t s)
      {
        return s <= max_back ? pdur[back(s)]
                             : cross_back[s - max_back - 1]->hours;
      };
      const auto look_wcol = [&](size_t s) -> std::optional<ColIndex>
      {
        if (s > max_back) {
          return cross_back[s - max_back - 1]->wcol;
        }
        const auto q_buid = blocks[period_starts[back(s)]].uid();
        const auto wcol_it = wcols.find(q_buid);
        return wcol_it != wcols.end() ? std::optional {wcol_it->second}
                                      : std::nullopt;
      };
      const auto periods_below = [&](double limit)
      {
        double offline = 0.0;
        size_t count = 0;
        for (size_t s = 1; s <= max_look && offline + look_hours(s) < limit;
             ++s)
        {
          offline += look_hours(s);
          ++count;
        }
        return count;
      };
      const size_t hot_periods = periods_below(hot_time);
      const size_t cold_periods = periods_below(cold_time);

      // C9: y_hot[p] ≤ Σ w[q] for q in [p-hot_periods, p-1]
      {
        auto row =
            SparseRow {
                .pin_scale = true,  // pure commitment logic
                .class_name = cname,
                .constraint_name = HotStartName,
                .variable_uid = cuid,
                .context = bctx,
            }
                .less_equal(0.0);
        row[hcol] = 1.0;
        for (size_t s = 1; s <= hot_periods; ++s) {
          if (const auto wcol = look_wcol(s)) {
            row[*wcol] = -1.0;
          }
        }
        if (!cyclic && initially_off && offline_since_initial < hot_time) {
          row.uppb = 1.0;
        }
        hr_rows[rep_buid] = lp.add_row(std::move(row));
      }

      // C10: y_warm[p] ≤ Σ w[q] for q in [p-cold_periods, p-hot_periods-1]
      {
        auto row =
            SparseRow {
                .pin_scale = true,  // pure commitment logic
                .class_name = cname,
                .constraint_name = WarmStartName,
                .variable_uid = cuid,
                .context = bctx,
            }
                .less_equal(0.0);
        row[wmcol] = 1.0;
        for (size_t s = hot_periods + 1; s <= cold_periods; ++s) {
          if (const auto wcol = look_wcol(s)) {
            row[*wcol] = -1.0;
          }
        }
        if (!cyclic && initially_off && offline_since_initial >= hot_time
            && offline_since_initial < cold_time)
        {
          row.uppb = 1.0;
        }
        wr_rows[rep_buid] = lp.add_row(std::move(row));
      }

      if (min_up_by_type) {
        // Off since before the horizon for less than a threshold: a
        // colder start is impossible, whatever happened since.
        if (!cyclic && initially_off && offline_since_initial < cold_time) {
          lp.set_col_uppb(ccol, 0.0);
          if (offline_since_initial < hot_time) {
            lp.set_col_uppb(wmcol, 0.0);
          }
        }
        std::vector<StartLookBack> look_back;
        look_back.reserve(cold_periods);
        for (size_t s = 1; s <= cold_periods; ++s) {
          look_back.push_back({.hours = look_hours(s), .wcol = look_wcol(s)});
        }
        add_startup_type_guards(scenario,
                                stage,
                                lp,
                                rep_buid,
                                {hcol, wmcol, ccol},
                                look_back,
                                hot_periods);
      }
    }

    if (!hcols.empty()) {
      hot_start_cols_[st_key] = std::move(hcols);
    }
    if (!wmcols.empty()) {
      warm_start_cols_[st_key] = std::move(wmcols);
    }
    if (!ccols.empty()) {
      cold_start_cols_[st_key] = std::move(ccols);
    }
    if (!st_rows.empty()) {
      startup_type_rows_[st_key] = std::move(st_rows);
    }
    if (!hr_rows.empty()) {
      hot_start_rows_[st_key] = std::move(hr_rows);
    }
    if (!wr_rows.empty()) {
      warm_start_rows_[st_key] = std::move(wr_rows);
    }
    if (min_up_by_type) {
      add_min_up_by_type_rows(
          scenario,
          stage,
          lp,
          period_starts,
          period_real,
          ucols,
          cross_link
              ? std::span<const CommitmentCrossPeriod> {cross_prev->history}
              : std::span<const CommitmentCrossPeriod> {},
          cyclic);
    }
  }

  // ── C9: Startup-count bounds per window (PLEXOS Max Starts + symmetric
  // Min Starts floor) ──
  //
  // Two-sided bound on the cumulative startup count over a rolling time
  // window:
  //
  //     min_starts  ≤  Σ_{p ∈ window} v[p]  ≤  max_starts
  //
  // Defaults: ``min_starts`` unset → 0 (no lower row); ``max_starts``
  // unset → +∞ (no upper row).  Each side emits ONE row per window when
  // the corresponding bound is set; both rows share the same accumulated
  // LHS so the per-window walk runs once even when both bounds apply.
  //
  // Window boundaries are determined by the SHARED ``starts_scope``:
  //   "hour"    →   1.0    (one row per period)
  //   "day"     →  24.0    (cumulative-duration boundary flush, mirror
  //                         of ``UserConstraint.daily_sum``)
  //   "week"    → 168.0    (or stage length if smaller — PLEXOS Max
  //                         Starts Week is the CEN PCP target use case)
  //   "horizon" → +∞       (one row per stage)
  //   N (int)   → N hours  (arbitrary window length)
  //
  // Scopes longer than the stage collapse to ``"horizon"`` (one row per
  // stage).  See ``Commitment::starts_window_hours`` for the resolved
  // mapping rules.
  const bool has_max_starts = commitment().max_starts.has_value();
  const bool has_min_starts = commitment().min_starts.has_value();
  if ((has_max_starts || has_min_starts) && !vcols.empty()
      && !drops("starts_scope"))
  {
    const double window_hours = commitment().starts_window_hours();
    const auto max_starts_v =
        has_max_starts ? static_cast<double>(*commitment().max_starts) : 0.0;
    const auto min_starts_v =
        has_min_starts ? static_cast<double>(*commitment().min_starts) : 0.0;

    BIndexHolder<RowIndex> ms_rows;
    auto fresh_row = [&] -> SparseRow
    {
      SparseRow r;
      r.pin_scale = true;  // pure commitment logic (Σ v vs a count)
      r.class_name = cname;
      r.constraint_name = MaxStartsName;
      r.variable_uid = cuid;
      return r;
    };
    SparseRow window_row = fresh_row();
    bool row_open = false;
    double acc_hours = 0.0;
    BlockUid window_end_block {};

    const auto flush_window = [&]
    {
      if (!row_open) {
        return;
      }
      // Emit upper-bound row when ``max_starts`` is set, lower-bound
      // row when ``min_starts`` is set.  Both share the same LHS
      // (window_row).  Clone the row for the second emission so each
      // gets its own copy with the appropriate sense.
      if (has_max_starts) {
        SparseRow upper_row {window_row};
        auto bound = std::move(upper_row).less_equal(max_starts_v);
        const auto row_idx = lp.add_row(std::move(bound));
        ms_rows[window_end_block] = row_idx;
      }
      // LP-size: a ``min_starts`` of 0 makes the lower row ``Σ v ≥ 0``,
      // which is trivially satisfied (every ``v`` has lowb ≥ 0) and can
      // never bind — skip it.  The row index is never stored, so no
      // dual output is lost.  Write-out rule: none — a constraint that
      // is always slack contributes no primal/dual to any stream.
      if (has_min_starts && min_starts_v > 0.0) {
        SparseRow lower_row {window_row};
        // Distinct constraint_name: the upper and lower rows share the
        // window context, so reusing ``max_starts`` collides in the
        // LinearProblem row-metadata dedup when both bounds are set.
        lower_row.constraint_name = MinStartsName;
        auto bound = std::move(lower_row).greater_equal(min_starts_v);
        // Capture the row index but don't store it in a dedicated
        // holder — sensitivity work on forced-commitment can read the
        // dual from the LP via the row name + window block.
        [[maybe_unused]] const auto lower_idx = lp.add_row(std::move(bound));
      }
      window_row = fresh_row();
      row_open = false;
      acc_hours = 0.0;
    };

    for (size_t p = 0; p < nperiods; ++p) {
      const auto pstart = period_starts[p];
      const double period_hours = period_real[p];
      const auto& rep_blk = blocks[pstart];
      if (!row_open) {
        window_row.context =
            make_block_context(scenario.uid(), stage.uid(), rep_blk.uid());
        row_open = true;
      }
      window_row[period_vcol[p]] = 1.0;
      acc_hours += period_hours;
      window_end_block = rep_blk.uid();
      if (window_hours > 0.0 && acc_hours >= window_hours) {
        flush_window();
      }
    }
    flush_window();  // close any open window at stage-end

    if (!ms_rows.empty()) {
      max_starts_rows_[st_key] = std::move(ms_rows);
    }
  }

  // Fast-start pricing: register the integer commitment columns of a
  // fast-start unit — u, plus v / w when `transition_integrality` makes
  // them binary and the hot / warm / cold tier selectors when
  // `startup_tier_integrality = integer` (otherwise they are continuous
  // and already free in the pricing LP) — so
  // the `pricing_mode = "fast_start"` pricing LP relaxes them while every
  // other integer stays pinned at the MIP incumbent.  Registration is
  // cheap and mode-independent; a relaxed (LP) commitment has no integer
  // to relax.
  if (!is_relax
      && is_fast_start(commitment().fast_start,
                       commitment().longest_min_up_time(),
                       commitment().min_down_time,
                       sc.options().fast_start_max_hours()))
  {
    std::vector<ColIndex> fs_cols;
    fs_cols.reserve(ucols.size() * (binary_transitions ? 3 : 1));
    for (const auto& [buid, col] : ucols) {
      fs_cols.push_back(col);
    }
    if (integer_tiers) {
      for (const auto* tiers :
           {&hot_start_cols_, &warm_start_cols_, &cold_start_cols_})
      {
        if (const auto it = tiers->find(st_key); it != tiers->end()) {
          for (const auto& [buid, col] : it->second) {
            fs_cols.push_back(col);
          }
        }
      }
    }
    if (binary_transitions) {
      for (const auto& [buid, col] : vcols) {
        fs_cols.push_back(col);
      }
      for (const auto& [buid, col] : wcols) {
        fs_cols.push_back(col);
      }
    }
    lp.add_fast_start_cols(fs_cols);
    // `selective`: v / w join the fast-start set if they are promoted.
    if (const auto it = m_selective_pending_.find(st_key);
        it != m_selective_pending_.end())
    {
      for (auto& pending : it->second) {
        pending.fast_start = true;
      }
    }
  }

  // Configuration commitment: couple the member shares to y.
  if (is_configuration_) {
    add_member_coupling(sc,
                        scenario,
                        stage,
                        lp,
                        block_ucol,
                        period_starts,
                        period_vcol,
                        cycle_weight,
                        chronological);
    gate_member_reserves(sc, scenario, stage, lp, block_ucol);
  }

  // Store index holders
  if (!startup_wear.empty()) {
    startup_wear_coefs_[st_key] = std::move(startup_wear);
  }
  if (!wear_a.empty()) {
    wear_a_[st_key] = std::move(wear_a);
    wear_b_[st_key] = std::move(wear_b);
    wear_pmin_[st_key] = std::move(wear_pmin);
  }
  if (!ucols.empty()) {
    status_cols_[st_key] = std::move(ucols);
  }
  if (!block_ucol.empty()) {
    block_status_cols_[st_key] = block_ucol;
  }
  if (!vcols.empty()) {
    startup_cols_[st_key] = std::move(vcols);
  }
  if (!wcols.empty()) {
    shutdown_cols_[st_key] = std::move(wcols);
  }
  if (!lrows.empty()) {
    logic_rows_[st_key] = std::move(lrows);
  }
  if (!gurows.empty()) {
    gen_upper_rows_[st_key] = std::move(gurows);
  }
  if (!glrows.empty()) {
    gen_lower_rows_[st_key] = std::move(glrows);
  }
  if (!erows.empty()) {
    exclusion_rows_[st_key] = std::move(erows);
  }
  if (!rurows.empty()) {
    ramp_up_rows_[st_key] = std::move(rurows);
  }
  if (!rdrows.empty()) {
    ramp_down_rows_[st_key] = std::move(rdrows);
  }

  // Register PAMPL-visible commitment columns so user constraints can
  // reference ``commitment("X").status`` / ``.startup`` / ``.shutdown``.
  // The block-keyed maps were populated above, fanning the period
  // representative column across every block in the period.
  static constexpr auto ampl_name = Element::class_name.snake_case();
  if (!block_ucol.empty()) {
    sc.add_ampl_variable(
        ampl_name, cuid, StatusName, scenario, stage, block_ucol);
  }
  if (!block_vcol.empty()) {
    sc.add_ampl_variable(
        ampl_name, cuid, StartupName, scenario, stage, block_vcol);
  }
  if (!block_wcol.empty()) {
    sc.add_ampl_variable(
        ampl_name, cuid, ShutdownName, scenario, stage, block_wcol);
  }

  return true;
}

std::span<const std::size_t> CommitmentLP::member_positions(
    const SystemContext& sc)
{
  if (!members_resolved_) {
    members_resolved_ = true;
    const auto& all = sc.elements<CommitmentLP>();
    for (std::size_t i = 0; i < all.size(); ++i) {
      if (all[i].commitment().configuration == uid()) {
        member_pos_.push_back(i);
      }
    }
  }
  return member_pos_;
}

void CommitmentLP::add_status_sum_rows(const SystemContext& sc,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       LinearProblem& lp,
                                       const BIndexHolder<ColIndex>& block_ucol)
{
  const auto& sum = commitment().status_sum;
  if (sum.empty()) {
    return;
  }
  if (status_terms_.empty()) {
    status_terms_.reserve(sum.size());
    for (const auto& term : sum) {
      status_terms_.emplace_back(
          sc.element_index(ObjectSingleId<CommitmentLP> {term.commitment}),
          term.coefficient.value_or(1.0));
    }
  }

  // The status keeps its own column: every consumer of it (rows, bounds,
  // user constraints, MIP start, outputs) reads one column, and the
  // solver presolve substitutes the equality.
  static constexpr std::string_view cname = Element::class_name.full_name();
  using Term = std::pair<ColIndex, double>;
  BIndexHolder<RowIndex> rows;
  std::vector<Term> terms;
  std::vector<Term> previous;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    terms.clear();
    for (const auto& [index, coefficient] : status_terms_) {
      // None where the other unit is out of service: its status is 0.
      if (const auto uc =
              sc.element(index).lookup_status_col(scenario, stage, buid))
      {
        terms.emplace_back(*uc, coefficient);
      }
    }
    if (const auto it = block_ucol.find(buid); it != block_ucol.end()) {
      terms.emplace_back(it->second, -1.0);
    }
    if (terms.empty() || terms == previous) {
      continue;  // nothing to link, or the same row as the block before
    }
    previous = terms;
    auto row =
        SparseRow {
            .pin_scale = true,  // pure commitment logic
            .class_name = cname,
            .constraint_name = StatusSumName,
            .variable_uid = uid(),
            .context = make_block_context(scenario.uid(), stage.uid(), buid),
        }
            .equal(0.0);
    for (const auto& [col, coefficient] : terms) {
      row[col] += coefficient;
    }
    rows[buid] = lp.add_row(std::move(row));
  }
  if (!rows.empty()) {
    status_sum_rows_[{scenario.uid(), stage.uid()}] = std::move(rows);
  }
}

BIndexHolder<ColIndex> CommitmentLP::add_aggregate_cols(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto cuid = uid();
  const auto& all = sc.elements<CommitmentLP>();
  const auto positions = member_positions(sc);
  const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);

  BIndexHolder<ColIndex> cols;
  BIndexHolder<RowIndex> rows;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
    auto row =
        SparseRow {
            .class_name = cname,
            .constraint_name = AggregateName,
            .variable_uid = cuid,
            .context = ctx,
        }
            .equal(0.0);
    bool any = false;
    bool unbounded = false;
    double pmax = 0.0;
    for (const auto pos : positions) {
      const auto& member = all[pos];
      if (!member.is_active(stage)) {
        continue;
      }
      const auto& gen = sc.element<GeneratorLP>(member.generator_sid());
      if (!gen.is_active(stage)) {
        continue;
      }
      const auto gcol = gen.lookup_generation_col(scenario, stage, buid);
      if (!gcol) {
        continue;
      }
      any = true;
      row[*gcol] = -1.0;
      const auto ub = lp.get_col_uppb(*gcol);
      if (std::isfinite(ub) && !is_infinity(ub, inf_lim)) {
        pmax = std::max(pmax, ub);
      } else {
        unbounded = true;
      }
    }
    if (!any) {
      continue;
    }
    // One member carries the unit at a time (Σ u_k = y ≤ 1, p_k ≤
    // pmax_k·u_k): the configuration output never exceeds max_k pmax_k.
    const auto col = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = unbounded ? LinearProblem::DblMax : pmax,
        .class_name = cname,
        .variable_name = GenerationName,
        .variable_uid = cuid,
        .context = ctx,
    });
    row[col] = 1.0;
    rows[buid] = lp.add_row(std::move(row));
    cols[buid] = col;
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!cols.empty()) {
    aggregate_cols_[st_key] = cols;
    aggregate_rows_[st_key] = std::move(rows);
  } else {
    aggregate_cols_.erase(st_key);
    aggregate_rows_.erase(st_key);
  }
  return cols;
}

bool CommitmentLP::add_member_to_lp(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BIndexHolder<ColIndex>& generation_cols,
    std::string_view target_name)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto cuid = uid();
  const auto noload = commitment().noload_cost.value_or(0.0);

  BIndexHolder<ColIndex> ucols;
  BIndexHolder<RowIndex> gurows;
  BIndexHolder<RowIndex> glrows;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto git = generation_cols.find(buid);
    if (git == generation_cols.end()) {
      continue;
    }
    const auto gcol = git->second;
    const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
    // Continuous share of the configuration status: the integrality
    // lives on the configuration's y (Σ_k u_k = y).
    const auto ucol = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 1.0,
        .cost = CostHelper::block_ecost(scenario, stage, block, noload),
        .pin_scale = true,
        .class_name = cname,
        .variable_name = StatusName,
        .variable_uid = cuid,
        .context = ctx,
    });
    ucols[buid] = ucol;

    // p_k ≤ pmax_k·u_k: the member dispatches only on its share, so its
    // Pmax must be finite.
    const auto pmax =
        finite_gated_pmax(lp, scenario, stage, gcol, buid, target_name);
    {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = GenUpperName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .less_equal(0.0);
      row[gcol] = 1.0;
      row[ucol] = -pmax;
      gurows[buid] = lp.add_row(std::move(row));
    }
    // p_k ≥ pmin_k·u_k (member pmin, else the column's lower bound).
    const auto pmin =
        pmin_.optval(stage.uid(), buid).value_or(lp.get_col_lowb(gcol));
    {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = GenLowerName,
              .variable_uid = cuid,
              .context = ctx,
          }
              .greater_equal(0.0);
      row[gcol] = 1.0;
      row[ucol] = -pmin;
      glrows[buid] = lp.add_row(std::move(row));
    }
  }
  if (ucols.empty()) {
    return true;
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  // The member burns its heat-rate curve on its share: breakpoints
  // bp_k·u_k, or a fuel mix would run both fuels on their cheap segment.
  gate_heat_rate_kinks(sc.element(generator_index_), st_key, ucols, lp);
  // PAMPL `commitment("<member>").status` reads the share u_k.
  static constexpr auto ampl_name = Element::class_name.snake_case();
  sc.add_ampl_variable(ampl_name, cuid, StatusName, scenario, stage, ucols);
  block_status_cols_[st_key] = ucols;
  gen_upper_rows_[st_key] = std::move(gurows);
  gen_lower_rows_[st_key] = std::move(glrows);
  status_cols_[st_key] = std::move(ucols);
  return true;
}

void CommitmentLP::gate_member_reserves(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BIndexHolder<ColIndex>& block_ucol)
{
  // The members ran before their configuration, so u_k exists for all of
  // them; the gating waits until here because the cold reserve needs y.
  const auto& all = sc.elements<CommitmentLP>();
  for (const auto pos : member_positions(sc)) {
    const auto& member = all[pos];
    const auto* member_ucols = member.find_status_cols(scenario, stage);
    if (member_ucols == nullptr || member_ucols->empty()) {
      continue;
    }
    const auto& gen = sc.element(member.generator_index_);
    // The configuration pmin holds on Σ_k p_k: taken as pmin·u_k on each
    // member it adds up to pmin·y over the fuel mix.
    const auto floor_at = [&](BlockUid buid, double gen_floor)
    {
      return std::max({
          gen_floor,
          member.pmin_.optval(stage.uid(), buid).value_or(gen_floor),
          pmin_.optval(stage.uid(), buid).value_or(gen_floor),
      });
    };
    gate_reserve_provisions_by_status(
        sc,
        scenario,
        stage,
        lp,
        member.generator_index_,
        *member_ucols,
        gen.lookup_generation_cols(scenario, stage),
        gen.capacity_col_at(stage),
        floor_at,
        &block_ucol);
  }
}

void CommitmentLP::add_member_coupling(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BIndexHolder<ColIndex>& block_ucol,
    std::span<const std::size_t> period_starts,
    std::span<const ColIndex> period_vcol,
    double cycle_weight,
    bool chronological)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto cuid = uid();
  const auto& all = sc.elements<CommitmentLP>();
  const auto positions = member_positions(sc);
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // Σ_k u_{k,b} − y_b = 0: on with one fuel mix, or off.
  BIndexHolder<RowIndex> share_rows;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto yit = block_ucol.find(buid);
    if (yit == block_ucol.end()) {
      continue;
    }
    auto row =
        SparseRow {
            .pin_scale = true,  // pure commitment logic
            .class_name = cname,
            .constraint_name = MemberShareName,
            .variable_uid = cuid,
            .context = make_block_context(scenario.uid(), stage.uid(), buid),
        }
            .equal(0.0);
    bool any = false;
    for (const auto pos : positions) {
      if (const auto uk = all[pos].lookup_status_col(scenario, stage, buid)) {
        row[*uk] = 1.0;
        any = true;
      }
    }
    if (!any) {
      continue;
    }
    row[yit->second] = -1.0;
    share_rows[buid] = lp.add_row(std::move(row));
  }
  if (!share_rows.empty()) {
    member_share_rows_[st_key] = std::move(share_rows);
  }

  // Member start (`startup_cost_mode = "member"`): s_k = u_k·v at each
  // period's first block, exact for v binary and u_k ∈ [0, 1]:
  //   s_k ≥ u_k + v − 1,  s_k ≤ u_k,  s_k ≤ v.
  // A start on a fuel mix gives s_k = u_k (priced c_k), a fuel switch
  // while on (v = 0) gives s_k = 0.  s_k is the member's PAMPL
  // `commitment("<member>").startup` (a start of the unit in that fuel),
  // fanned over the blocks of the period like the configuration's v.
  if (!chronological || !commitment().member_startup_cost()) {
    return;
  }
  const auto& blocks = stage.blocks();
  const auto cost_factor = cycle_weight
      * CostHelper::cost_factor(scenario.probability_factor(),
                                stage.discount_factor());
  static constexpr auto ampl_name = Element::class_name.snake_case();
  std::vector<BIndexHolder<ColIndex>> member_scols(positions.size());
  for (std::size_t p = 0; p < period_starts.size(); ++p) {
    const auto vcol = period_vcol[p];
    const auto first = period_starts[p];
    const auto last =
        (p + 1 < period_starts.size()) ? period_starts[p + 1] : blocks.size();
    const auto buid = blocks[first].uid();
    const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
    for (std::size_t m = 0; m < positions.size(); ++m) {
      const auto& member = all[positions[m]];
      const auto uk = member.lookup_status_col(scenario, stage, buid);
      if (!uk) {
        continue;
      }
      const auto ck =
          member.member_startup_cost_at(stage.uid(), buid).value_or(0.0);
      const auto scol = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = 1.0,
          .cost = ck * cost_factor,
          .class_name = cname,
          .variable_name = MemberStartupName,
          .variable_uid = member.uid(),
          .context = ctx,
      });
      auto lower =
          SparseRow {
              .class_name = cname,
              .constraint_name = MemberStartupName,
              .variable_uid = member.uid(),
              .context = ctx,
          }
              .greater_equal(-1.0);
      lower[scol] = 1.0;
      lower[*uk] = -1.0;
      lower[vcol] = -1.0;
      std::ignore = lp.add_row(std::move(lower));
      auto upper_u =
          SparseRow {
              .pin_scale = true,
              .class_name = cname,
              .constraint_name = MemberStartupUName,
              .variable_uid = member.uid(),
              .context = ctx,
          }
              .less_equal(0.0);
      upper_u[scol] = 1.0;
      upper_u[*uk] = -1.0;
      std::ignore = lp.add_row(std::move(upper_u));
      auto upper_v =
          SparseRow {
              .pin_scale = true,
              .class_name = cname,
              .constraint_name = MemberStartupVName,
              .variable_uid = member.uid(),
              .context = ctx,
          }
              .less_equal(0.0);
      upper_v[scol] = 1.0;
      upper_v[vcol] = -1.0;
      std::ignore = lp.add_row(std::move(upper_v));
      for (auto b = first; b < last; ++b) {
        member_scols[m][blocks[b].uid()] = scol;
      }
    }
  }
  for (std::size_t m = 0; m < positions.size(); ++m) {
    if (!member_scols[m].empty()) {
      sc.add_ampl_variable(ampl_name,
                           all[positions[m]].uid(),
                           StartupName,
                           scenario,
                           stage,
                           member_scols[m]);
    }
  }
}

std::string commitment_member_name(const Commitment& c,
                                   const CommitmentMember& m)
{
  if (m.name.has_value()) {
    return *m.name;
  }
  const auto* name = std::get_if<Name>(&m.generator);
  return std::format(
      "{}:{}",
      c.name,
      name != nullptr ? *name : std::to_string(std::get<Uid>(m.generator)));
}

std::vector<Commitment> expand_commitment_members(
    std::span<const Commitment> commitments)
{
  const auto is_sum = [](const Commitment& c) { return !c.status_sum.empty(); };
  if (std::ranges::none_of(commitments,
                           [&](const Commitment& c)
                           { return c.is_configuration() || is_sum(c); }))
  {
    return {};
  }
  Uid next = 0;
  for (const auto& c : commitments) {
    next = std::max(next, c.uid);
  }
  std::vector<Commitment> out;
  out.reserve(commitments.size());
  for (const auto& c : commitments) {
    for (const auto& m : c.members) {
      ++next;
      out.push_back(Commitment {
          .uid = next,
          .name = commitment_member_name(c, m),
          .active = c.active,
          .type = c.type,
          .description = std::format("member of configuration '{}'", c.name),
          .generator = m.generator,
          .startup_cost = m.startup_cost,
          .noload_cost = m.noload_cost,
          .pmin = m.pmin,
          .relax = OptBool {true},
          .configuration = c.uid,
      });
    }
    out.push_back(c);
  }
  // The terms of a status sum are built before the sum.
  std::ranges::stable_partition(out, std::not_fn(is_sum));
  return out;
}

bool CommitmentLP::power_based_applies(const StageLP& stage,
                                       bool point,
                                       bool expandable)
{
  const char* why = nullptr;
  if (point) {
    why = "point-sampled stage";
  } else if (expandable) {
    why = "expandable generator";
  }
  if (why == nullptr) {
    return true;
  }
  if (!power_based_warned_) {
    power_based_warned_ = true;
    SPDLOG_WARN(
        "Commitment '{}': uc_formulation power_based is not applied on a "
        "{} (stage {}); the energy-block rows are used",
        commitment().name,
        why,
        stage.uid());
  }
  return false;
}

void CommitmentLP::add_reserve_ramp_rows(const SystemContext& sc,
                                         const ScenarioLP& scenario,
                                         const StageLP& stage,
                                         LinearProblem& lp,
                                         std::span<const RampBlock> ramp_blocks)
{
  static constexpr double minutes_per_hour = 60.0;
  static constexpr std::string_view cname = Element::class_name.full_name();
  const double tau =
      commitment().reserve_ramp_minutes.value_or(0.0) / minutes_per_hour;
  if (tau <= 0.0) {
    return;
  }

  // Cold reserve is offered while OFF: a start delivers it, not this ramp.
  std::vector<const ReserveProvisionLP*> provisions;
  for (const auto& rprov : sc.elements<ReserveProvisionLP>()) {
    if (rprov.has_generator() && !rprov.offline()
        && sc.element_index(rprov.generator_sid()) == generator_index_)
    {
      provisions.push_back(&rprov);
    }
  }
  if (provisions.empty()) {
    return;
  }

  BIndexHolder<RowIndex> up_rows;
  BIndexHolder<RowIndex> down_rows;
  for (const auto& rb : ramp_blocks) {
    if (rb.step <= 0.0) {
      continue;
    }
    // A block shorter than tau: the ramp row itself, plus the reserve.
    const double share = std::min(1.0, tau / rb.step);
    const auto add_direction = [&](bool up)
    {
      const auto base = up ? rb.up : rb.down;
      // No rate in this block (only a start / stop allowance): no limit.
      const auto rate =
          (up ? ramp_up_ : ramp_down_).optval(stage.uid(), rb.buid);
      if (!base || !rate) {
        return;
      }
      std::vector<ColIndex> reserves;
      for (const auto* rprov : provisions) {
        if (const auto col = up
                ? rprov->lookup_up_provision_col(scenario, stage, rb.buid)
                : rprov->lookup_dn_provision_col(scenario, stage, rb.buid))
        {
          reserves.push_back(*col);
        }
      }
      if (reserves.empty()) {
        return;
      }
      const auto& src = lp.row_at(*base);
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = up ? ReserveRampUpName : ReserveRampDownName,
              .variable_uid = uid(),
              .context =
                  make_block_context(scenario.uid(), stage.uid(), rb.buid),
          }
              .less_equal(src.uppb * share);
      for (const auto& [col, coef] : src.cmap) {
        row[col] = coef * share;
      }
      // PB5 / PB6 already carry the reserve: its coefficient stays 1.
      for (const auto col : reserves) {
        row[col] = 1.0;
      }
      // The C4 row gives a starting unit SU only; once on, it also has its
      // ramp for the reserve.
      if (up && rb.start_col) {
        row[*rb.start_col] -= *rate * rb.step * share;
      }
      (up ? up_rows : down_rows)[rb.buid] = lp.add_row(std::move(row));
    };
    add_direction(true);
    add_direction(false);
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!up_rows.empty()) {
    reserve_ramp_up_rows_[st_key] = std::move(up_rows);
  }
  if (!down_rows.empty()) {
    reserve_ramp_down_rows_[st_key] = std::move(down_rows);
  }
}

void CommitmentLP::add_power_based(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BIndexHolder<ColIndex>& generation_cols,
    std::span<const std::size_t> block_period,
    std::span<const std::size_t> period_starts,
    std::span<const double> period_real,
    const BIndexHolder<ColIndex>& ucols,
    std::span<const ColIndex> period_vcol,
    std::span<const ColIndex> period_wcol,
    bool cyclic,
    double initial_u,
    bool horizon_start)
{
  const auto& blocks = stage.blocks();
  const auto nblocks = blocks.size();
  // Every block needs its generation column: the trapezoid chains the
  // boundaries, so a P1-elided block (zero pmax) breaks the chain — fall
  // back to its absence as a zero-power block is not representable here.
  if (std::ranges::any_of(blocks,
                          [&](const auto& b)
                          { return !generation_cols.contains(b.uid()); }))
  {
    SPDLOG_WARN(
        "Commitment '{}': power_based needs a generation column in every "
        "block of stage {}; some blocks were elided (zero pmax) — the "
        "boundary rows are skipped there",
        commitment().name,
        stage.uid());
    return;
  }

  PowerBasedUnit unit;
  unit.class_name = Element::class_name.full_name();
  unit.uid = uid();
  unit.scenario_uid = scenario.uid();
  unit.stage_uid = stage.uid();
  unit.cyclic = cyclic;
  unit.initial_u = initial_u;
  unit.has_ramp_up = ramp_up_.has_value();
  unit.has_ramp_down = ramp_down_.has_value();
  const auto& gen = sc.element(generator_index_).generator();
  // At an internal phase boundary the initial power is unknown (P̂_0
  // free), never the horizon's `initial_power` again (#1099).
  const bool phase_boundary_start =
      sc.simulation().prev_stage(stage).second != nullptr;
  if (!cyclic && !phase_boundary_start) {
    if (commitment().initial_power) {
      unit.initial_power = commitment().initial_power;
    } else if (horizon_start && gen.initial_generation) {
      unit.initial_power = gen.initial_generation;
    }
  }
  unit.startup_trajectory = commitment().startup_trajectory;
  unit.shutdown_trajectory = commitment().shutdown_trajectory;
  unit.trajectory_step = commitment().trajectory_step.value_or(1.0);

  // Reserve provisions of this generator: their headroom rows were gated
  // by u (`g ± r` vs `Pmax·u` / `floor·u`).  The power-based rows carry
  // the reserves at the boundary (PB3–PB6); the headroom rows lose their
  // generation term and keep only the status gate `r ≤ cap·u`.
  std::vector<const ReserveProvisionLP*> provisions;
  for (const auto& rprov : sc.elements<ReserveProvisionLP>()) {
    if (rprov.has_generator()
        && sc.element_index(rprov.generator_sid()) == generator_index_)
    {
      provisions.push_back(&rprov);
    }
  }

  const auto nperiods = period_starts.size();
  for (std::size_t p = 0; p < nperiods; ++p) {
    const auto rep = blocks[period_starts[p]].uid();
    unit.ucol.push_back(ucols.at(rep));
    unit.vcol.push_back(period_vcol[p]);
    unit.wcol.push_back(period_wcol[p]);
  }
  unit.period_start.assign(nperiods, 0.0);
  for (std::size_t p = 1; p < nperiods; ++p) {
    unit.period_start[p] = unit.period_start[p - 1] + period_real[p - 1];
  }

  for (std::size_t i = 0; i < nblocks; ++i) {
    const auto buid = blocks[i].uid();
    const auto gcol = generation_cols.at(buid);
    // Power-based rows (PB1–PB6), the ramp defaults and the reserve
    // floor below all use it as a coefficient: finite or fail.
    const auto pmax =
        finite_gated_pmax(lp, scenario, stage, gcol, buid, gen.name);
    const auto pmin =
        pmin_.optval(stage.uid(), buid).value_or(lp.get_col_lowb(gcol));
    unit.buid.push_back(buid);
    unit.gcol.push_back(gcol);
    unit.dt.push_back(stage.real_duration(blocks[i]));
    unit.pmax.push_back(pmax);
    unit.pmin.push_back(pmin);
    const auto ru = ramp_up_.optval(stage.uid(), buid);
    const auto rd = ramp_down_.optval(stage.uid(), buid);
    unit.ramp_up.push_back(ru.value_or(pmax));
    unit.ramp_down.push_back(rd.value_or(pmax));
    // SU / SD default (§4.6): a ramp-limited unit starts / stops through
    // at most P + RU·Δ_b (P + RD·Δ_b), so a start or a stop cannot jump
    // past its own ramp; without a ramp the unit is quick (P̄).  The
    // clamp to [P, P̄] is applied by add_power_based_rows.
    const auto dt_b = unit.dt.back();
    unit.startup_cap.push_back(startup_ramp_.optval(stage.uid(), buid)
                                   .value_or(ru ? pmin + (*ru * dt_b) : pmax));
    unit.shutdown_cap.push_back(shutdown_ramp_.optval(stage.uid(), buid)
                                    .value_or(rd ? pmin + (*rd * dt_b) : pmax));
    unit.period.push_back(block_period[i]);

    std::vector<ColIndex> rup;
    std::vector<ColIndex> rdn;
    const auto ucol = unit.ucol[block_period[i]];
    for (const auto* rprov : provisions) {
      if (rprov->offline()) {
        continue;  // cold reserve: offered while OFF, no headroom
      }
      if (const auto col =
              rprov->lookup_up_provision_col(scenario, stage, buid))
      {
        rup.push_back(*col);
        if (const auto row =
                rprov->lookup_up_provision_row(scenario, stage, buid))
        {
          // g + r − Pmax·u ≤ 0  →  r − Pmax·u ≤ 0
          lp.set_coeff(*row, gcol, 0.0);
        }
      }
      if (const auto col =
              rprov->lookup_dn_provision_col(scenario, stage, buid))
      {
        rdn.push_back(*col);
        if (const auto row =
                rprov->lookup_dn_provision_row(scenario, stage, buid))
        {
          // g − r − floor·u ≥ 0  →  (P̄ − P)·u − r ≥ 0
          lp.set_coeff(*row, gcol, 0.0);
          lp.set_coeff(*row, ucol, std::max(pmax - pmin, 0.0));
          lp.row_at(*row).lowb = 0.0;
        }
      }
    }
    unit.reserve_up.push_back(std::move(rup));
    unit.reserve_dn.push_back(std::move(rdn));
  }

  auto res = add_power_based_rows(unit, lp);
  if (commitment().reserve_ramp_minutes) {
    std::vector<RampBlock> ramp_blocks;
    ramp_blocks.reserve(nblocks);
    for (std::size_t i = 0; i < nblocks; ++i) {
      ramp_blocks.push_back({
          .buid = blocks[i].uid(),
          .up =
              i < res.ramp_up_rows.size() ? res.ramp_up_rows[i] : std::nullopt,
          .down = i < res.ramp_down_rows.size() ? res.ramp_down_rows[i]
                                                : std::nullopt,
          .step = unit.dt[i],
      });
    }
    add_reserve_ramp_rows(sc, scenario, stage, lp, ramp_blocks);
  }
  BIndexHolder<ColIndex> pcols;
  map_reserve(pcols, nblocks);
  for (std::size_t i = 0; i < res.power.size(); ++i) {
    pcols[blocks[i].uid()] = res.power[i];
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!pcols.empty()) {
    sc.add_ampl_variable(Element::class_name.snake_case(),
                         uid(),
                         PowerName,
                         scenario,
                         stage,
                         pcols);
    power_cols_[st_key] = std::move(pcols);
  }
}

std::vector<ColIndex> CommitmentLP::selective_transition_cols() const
{
  std::vector<ColIndex> cols;
  for (const auto& [st_key, pending] : m_selective_pending_) {
    for (const auto& entry : pending) {
      cols.push_back(entry.col);
    }
  }
  return cols;
}

void CommitmentLP::promote_transitions(SystemContext& sc, LinearProblem& lp)
{
  for (const auto& [st_key, pending] : m_selective_pending_) {
    std::vector<ColIndex> fs_cols;
    for (const auto& entry : pending) {
      lp.set_col_integer(entry.col);
      sc.add_integer_variable(entry.key,
                              entry.col,
                              IntegerDomain::Binary,
                              entry.scope,
                              entry.group,
                              std::span<const BlockUid> {entry.blocks});
      if (entry.fast_start) {
        fs_cols.push_back(entry.col);
      }
    }
    if (!fs_cols.empty()) {
      lp.add_fast_start_cols(fs_cols);
    }
  }
  m_selective_pending_.clear();
  m_continuous_transitions_ = false;
}

bool transition_tie_safe_row(std::string_view constraint_name)
{
  static constexpr auto safe = std::to_array<std::string_view>({
      CommitmentLP::LogicName,
      CommitmentLP::ExclusionName,
      CommitmentLP::MinUpTimeName,
      CommitmentLP::MinDownTimeName,
      CommitmentLP::MinUpCrossName,
      CommitmentLP::MinDownCrossName,
      CommitmentLP::MaxStartsName,
  });
  return std::ranges::contains(safe, constraint_name);
}

std::size_t promote_selective_transitions(std::span<CommitmentLP> commitments,
                                          SystemContext& sc,
                                          LinearProblem& lp)
{
  // Candidate columns → owning unit (index into @p commitments), over the
  // column range the candidates span.
  constexpr auto none = std::numeric_limits<std::uint32_t>::max();
  std::vector<std::pair<std::size_t, std::uint32_t>> candidates;
  [[maybe_unused]] std::size_t n_units = 0;
  for (std::size_t unit = 0; unit < commitments.size(); ++unit) {
    const auto cols = commitments[unit].selective_transition_cols();
    n_units += cols.empty() ? 0 : 1;
    for (const auto& col : cols) {
      candidates.emplace_back(to_size(col), static_cast<std::uint32_t>(unit));
    }
  }
  if (candidates.empty()) {
    return 0;
  }
  const auto [lo_it, hi_it] = std::ranges::minmax_element(
      candidates, {}, &std::pair<std::size_t, std::uint32_t>::first);
  const auto lo = lo_it->first;
  const auto hi = hi_it->first;
  std::vector<std::uint32_t> owner(hi - lo + 1, none);
  std::vector<bool> needs_binary(commitments.size(), false);
  for (const auto& [col, unit] : candidates) {
    owner[col - lo] = unit;
    // A negative start / stop cost rewards v = w > 0; a positive lower
    // bound (set after the build) forbids lowering a tie to 0.
    const auto& sc_col = lp.col_at(ColIndex {static_cast<Index>(col)});
    if (sc_col.cost < 0.0 || sc_col.lowb > 0.0) {
      needs_binary[unit] = true;
    }
  }

  // Every row but the unit's own tie-safe rows: a candidate there needs
  // integrality (ramp SU·v / SD·w, startup tiers, power-based rows,
  // min starts, user / PAMPL rows, any other element's row).
  static constexpr auto cname = CommitmentLP::Element::class_name.full_name();
  for (const auto& row : lp.get_rows()) {
    if (row.class_name == cname && transition_tie_safe_row(row.constraint_name))
    {
      continue;
    }
    for (const auto& [col, coef] : row.cmap) {
      const auto c = to_size(col);
      if (coef == 0.0 || c < lo || c > hi) {
        continue;
      }
      if (const auto unit = owner[c - lo]; unit != none) {
        needs_binary[unit] = true;
      }
    }
  }

  std::size_t promoted = 0;
  for (std::size_t unit = 0; unit < commitments.size(); ++unit) {
    if (needs_binary[unit]) {
      commitments[unit].promote_transitions(sc, lp);
      ++promoted;
    }
  }
  SPDLOG_DEBUG(
      "transition_integrality = selective: {} of {} units keep binary "
      "startup / shutdown ({} continuous columns considered)",
      promoted,
      n_units,
      candidates.size());
  return promoted;
}

bool CommitmentLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  // A relaxed element is continuous in [0, 1]: write the LP value as is.
  const bool relaxed = commitment().relax.value_or(false);

  // ``status`` / ``startup`` / ``shutdown`` are binary LP
  // variables — emit via the integer-snapping overload so the
  // output parquet carries exact 0/1 values.  See
  // ``OutputContext::add_col_sol_integer`` for the rationale.
  out.add_col_sol_integer(cname, StatusName, pid, status_cols_, relaxed);
  out.add_col_cost(cname, StatusName, pid, status_cols_);
  // Continuous v / w (`transition_integrality = continuous`, or
  // `selective` not promoted): remove v = w ties before snapping, so a
  // tie x = ½ is written 0 / 0 (the exact model's value), not 1 / 1.
  if (has_continuous_transitions()) {
    out.add_transition_sol_integer(cname,
                                   StartupName,
                                   ShutdownName,
                                   pid,
                                   startup_cols_,
                                   shutdown_cols_,
                                   relaxed);
    out.add_col_cost(cname, StartupName, pid, startup_cols_);
    out.add_col_cost(cname, ShutdownName, pid, shutdown_cols_);
  } else {
    out.add_col_sol_integer(cname, StartupName, pid, startup_cols_, relaxed);
    out.add_col_cost(cname, StartupName, pid, startup_cols_);
    out.add_col_sol_integer(cname, ShutdownName, pid, shutdown_cols_, relaxed);
    out.add_col_cost(cname, ShutdownName, pid, shutdown_cols_);
  }

  // Max-starts cap row duals (one per scope window, indexed by the
  // window-ending block).  Empty when ``commitment.max_starts`` is
  // unset; the dual surfaces the shadow $-per-extra-startup the LP
  // would pay if the cap were relaxed by 1 event, useful for
  // sensitivity work on cycling-limited units.
  out.add_row_dual(cname, MaxStartsName, pid, max_starts_rows_);
  // Unit out of service for the whole phase (`lp_reduction`): off.
  out.add_col_sol_zeros(cname, StatusName, pid, zero_status_, /*binary=*/true);
  out.add_col_sol_zeros(
      cname, StartupName, pid, zero_transitions_, /*binary=*/true);
  out.add_col_sol_zeros(
      cname, ShutdownName, pid, zero_transitions_, /*binary=*/true);
  // power_based: instantaneous power at the end of every block [MW]
  out.add_col_sol(cname, PowerName, pid, power_cols_);

  out.add_row_dual(cname, LogicName, pid, logic_rows_);
  out.add_row_dual(cname, GenUpperName, pid, gen_upper_rows_);
  out.add_row_dual(cname, GenLowerName, pid, gen_lower_rows_);
  out.add_row_dual(cname, ExclusionName, pid, exclusion_rows_);
  out.add_row_dual(cname, RampUpName, pid, ramp_up_rows_);
  out.add_row_dual(cname, RampDownName, pid, ramp_down_rows_);
  out.add_row_dual(cname, ReserveRampUpName, pid, reserve_ramp_up_rows_);
  out.add_row_dual(cname, ReserveRampDownName, pid, reserve_ramp_down_rows_);

  // Segment col/row outputs moved to GeneratorLP::add_to_output —
  // piecewise heat-rate slacks now live there alongside the gen
  // columns they augment.

  out.add_row_dual(cname, MinUpTimeName, pid, min_up_time_rows_);
  out.add_row_dual(cname, MinDownTimeName, pid, min_down_time_rows_);

  out.add_col_sol(cname, HotStartName, pid, hot_start_cols_);
  out.add_col_cost(cname, HotStartName, pid, hot_start_cols_);
  out.add_col_sol(cname, WarmStartName, pid, warm_start_cols_);
  out.add_col_cost(cname, WarmStartName, pid, warm_start_cols_);
  out.add_col_sol(cname, ColdStartName, pid, cold_start_cols_);
  out.add_col_cost(cname, ColdStartName, pid, cold_start_cols_);
  out.add_row_dual(cname, StartupTypeName, pid, startup_type_rows_);

  // Configuration commitment: the configuration output Σ_k p_k and the
  // dual of the share row Σ_k u_k = y.
  out.add_col_sol(cname, GenerationName, pid, aggregate_cols_);
  out.add_row_dual(cname, MemberShareName, pid, member_share_rows_);
  out.add_row_dual(cname, StatusSumName, pid, status_sum_rows_);
  out.add_row_dual(cname, HotStartName, pid, hot_start_rows_);
  out.add_row_dual(cname, WarmStartName, pid, warm_start_rows_);

  // ── Usage accounting (`options.output_usage_metrics`) ─────────────
  //   Commitment/usage_pmin_sol    — committed floor [MW] while ON
  //                                  (`committed_pmin`), so a
  //                                  post-processor can apply any
  //                                  "near pmin" band;
  //   Commitment/usage_at_pmin_sol — u when the unit sits at its floor
  //                                  (p ≤ Pmin·u + tolerance), else 0;
  //                                  × block hours = hours at pmin.
  if (out.options().output_usage_metrics() && !is_machine_) {
    add_usage_to_output(out);
  }
  if (!startup_wear_coefs_.empty() || !wear_a_.empty()) {
    add_wear_to_output(out);
  }

  return true;
}

std::optional<ColIndex> CommitmentLP::gated_col(const SystemContext& sc,
                                                const ScenarioLP& scenario,
                                                const StageLP& stage,
                                                BlockUid buid) const
{
  if (is_configuration_) {
    return lookup_aggregate_col(scenario, stage, buid);
  }
  if (is_machine_) {
    return std::nullopt;
  }
  if (!targets_demand_) {
    return sc.element(generator_index_)
        .lookup_generation_col(scenario, stage, buid);
  }
  const auto& cols =
      sc.element(demand_index_).lookup_load_cols(scenario, stage);
  if (const auto it = cols.find(buid); it != cols.end()) {
    return it->second;
  }
  return std::nullopt;
}

void CommitmentLP::add_wear_to_output(OutputContext& out) const
{
  // Operation wear costs, split from the other commitment costs:
  //   Commitment/startup_wear_cost_sol   — wear × v  [$ per start event]
  //                                        at the period's first block;
  //   Commitment/operation_wear_cost_sol — a·u + b·(p − Pmin·u)  [$/h].
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto& sc = out.system_context();

  STBIndexHolder<double> start_values;
  map_reserve(start_values, startup_wear_coefs_.size());
  for (const auto& [st_key, coefs] : startup_wear_coefs_) {
    const auto cit = startup_cols_.find(st_key);
    if (cit == startup_cols_.end()) {
      continue;
    }
    for (const auto& [buid, coef] : coefs) {
      if (const auto vit = cit->second.find(buid); vit != cit->second.end()) {
        start_values[st_key][buid] = coef * out.primal(vit->second);
      }
    }
  }
  STBIndexHolder<double> op_values;
  map_reserve(op_values, wear_a_.size());
  const auto& sys = sc.system();
  for (const auto& scenario : sys.scene().scenarios()) {
    for (const auto& stage : sys.phase().stages()) {
      const auto st_key = std::tuple {scenario.uid(), stage.uid()};
      const auto ait = wear_a_.find(st_key);
      if (ait == wear_a_.end()) {
        continue;
      }
      const auto& bvals = wear_b_.at(st_key);
      const auto& pvals = wear_pmin_.at(st_key);
      for (const auto& [buid, a] : ait->second) {
        const auto ucol = lookup_status_col(scenario, stage, buid);
        const auto gcol = gated_col(sc, scenario, stage, buid);
        if (!ucol || !gcol) {
          continue;
        }
        const double u = out.primal(*ucol);
        const double p = out.primal(*gcol);
        op_values[st_key][buid] =
            (a * u) + (bvals.at(buid) * (p - (pvals.at(buid) * u)));
      }
    }
  }
  out.add_col_sol_values(cname, StartupWearCostName, id(), start_values);
  out.add_col_sol_values(cname, OperationWearCostName, id(), op_values);
}

void CommitmentLP::add_usage_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto& sc = out.system_context();
  const auto& sys = sc.system();
  const GeneratorLP* gen =
      targets_generator() ? &sc.element(generator_index_) : nullptr;

  STBIndexHolder<double> pmin_values;
  STBIndexHolder<double> at_pmin_values;
  for (const auto& scenario : sys.scene().scenarios()) {
    for (const auto& stage : sys.phase().stages()) {
      const auto st_key = std::tuple {scenario.uid(), stage.uid()};
      for (const auto& block : stage.blocks()) {
        const auto buid = block.uid();
        const auto ucol = lookup_status_col(scenario, stage, buid);
        // No status column of an active unit (`lp_reduction`): it is off.
        const auto off_it = zero_status_.find(st_key);
        const bool known_off =
            off_it != zero_status_.end() && off_it->second.contains(buid);
        if (!ucol && !known_off) {
          continue;
        }
        const double u = ucol ? out.primal(*ucol) : 0.0;
        // Floor of a committed unit: the larger of the generator pmin
        // (scaled by a scheduled maintenance outage) and the
        // commitment's own pmin.
        const double gen_floor = gen != nullptr
            ? gen->param_pmin(stage.uid(), buid).value_or(0.0)
                * gen->available_fraction_at(scenario, stage, buid)
            : 0.0;
        const double pmin = std::max(
            gen_floor, committed_pmin(stage.uid(), buid).value_or(0.0));
        const auto gcol = gated_col(sc, scenario, stage, buid);
        const double p = gcol ? out.primal(*gcol) : 0.0;
        pmin_values[st_key][buid] = pmin;
        const double tol =
            usage_at_pmin_abs_tol + (usage_at_pmin_rel_tol * pmin);
        const bool at_floor = u > usage_on_status && p <= (pmin * u) + tol;
        at_pmin_values[st_key][buid] = at_floor ? u : 0.0;
      }
    }
  }
  out.add_col_sol_values(cname, UsagePminName, id(), pmin_values);
  out.add_col_sol_values(cname, UsageAtPminName, id(), at_pmin_values);
}

auto find_unit_commitment(const SystemContext& sc,
                          ElementIndex<GeneratorLP> gen_index,
                          const StageLP& stage) -> const CommitmentLP*
{
  for (const auto& cm : sc.elements<CommitmentLP>()) {
    if (cm.targets_generator() && cm.is_active(stage)
        && sc.element_index(cm.generator_sid()) == gen_index)
    {
      return &cm;
    }
  }
  return nullptr;
}

auto committed_pmin(const CommitmentLP* cmt,
                    const GeneratorLP& gen,
                    StageUid stage_uid,
                    BlockUid block_uid) -> double
{
  const auto gen_pmin = gen.param_pmin(stage_uid, block_uid).value_or(0.0);
  if (cmt == nullptr) {
    return gen_pmin;
  }
  return std::max(gen_pmin,
                  cmt->committed_pmin(stage_uid, block_uid).value_or(0.0));
}

auto find_noload_fuel_commitment(const SystemContext& sc,
                                 const GeneratorLP& gen) -> const CommitmentLP*
{
  for (const auto& cmt : sc.elements<CommitmentLP>()) {
    if (!cmt.targets_generator()
        || cmt.commitment().noload_fuel.value_or(0.0) == 0.0)
    {
      continue;
    }
    if (sc.element<GeneratorLP>(cmt.generator_sid()).uid() == gen.uid()) {
      return &cmt;
    }
  }
  return nullptr;
}

auto generator_fuel_burn_legs(const GeneratorLP& gen,
                              const CommitmentLP* cmt,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              BlockUid buid)
    -> std::vector<std::pair<ColIndex, double>>
{
  auto legs = gen.fuel_burn_legs(scenario, stage, buid);
  if (cmt != nullptr) {
    if (const auto leg = cmt->noload_fuel_leg(scenario, stage, buid)) {
      legs.push_back(*leg);
    }
  }
  return legs;
}

/// C6 / C7 min up / down rows of one (scenario, stage), at period level
/// (moved out of `add_to_lp`, at the readability-function-size limit).
void CommitmentLP::add_min_up_down_rows(const ScenarioLP& scenario,
                                        const StageLP& stage,
                                        LinearProblem& lp,
                                        std::span<const size_t> period_starts,
                                        std::span<const double> period_real,
                                        const BIndexHolder<ColIndex>& ucols,
                                        const BIndexHolder<ColIndex>& vcols,
                                        const BIndexHolder<ColIndex>& wcols,
                                        bool cyclic,
                                        double min_up_hours,
                                        double min_down_hours)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto cuid = uid();
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto& blocks = stage.blocks();
  const auto nperiods = period_starts.size();

  if (min_up_hours > 0.0 && !ucols.empty() && !vcols.empty()) {
    BIndexHolder<RowIndex> mut_rows;
    map_reserve(mut_rows, nperiods);

    const auto& period_dur = period_real;

    for (size_t p = 0; p < nperiods; ++p) {
      const auto rep_buid = blocks[period_starts[p]].uid();
      const auto vcol_it = vcols.find(rep_buid);
      if (vcol_it == vcols.end()) {
        continue;
      }

      // Count how many periods from p onward cover min_up_hours
      // (cyclic: wrapping around the cycle, at most all its periods)
      double accum_hours = 0.0;
      size_t ut_periods = 0;
      const size_t ut_limit = cyclic ? nperiods : nperiods - p;
      for (size_t s = 0; s < ut_limit && accum_hours < min_up_hours; ++s) {
        accum_hours += period_dur[(p + s) % nperiods];
        ++ut_periods;
      }
      if (cyclic && p == 0 && accum_hours < min_up_hours - 1e-9) {
        SPDLOG_WARN(
            "Commitment {}: min_up_time {} h ≥ cycle length {} h — capped "
            "at the cycle (a cyclic unit then cannot cycle within it)",
            commitment().name,
            min_up_hours,
            accum_hours);
      }
      if (ut_periods <= 1) {
        continue;  // trivially satisfied
      }

      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = MinUpTimeName,
              .variable_uid = cuid,
              .context =
                  make_block_context(scenario.uid(), stage.uid(), rep_buid),
          }
              .greater_equal(0.0);
      // Σ u[q] - UT_periods · v[p] ≥ 0
      for (size_t s = 0; s < ut_periods; ++s) {
        const auto q = (p + s) % nperiods;
        const auto q_buid = blocks[period_starts[q]].uid();
        const auto ucol_it = ucols.find(q_buid);
        if (ucol_it != ucols.end()) {
          row[ucol_it->second] = 1.0;
        }
      }
      row[vcol_it->second] = -static_cast<double>(ut_periods);
      mut_rows[rep_buid] = lp.add_row(std::move(row));
    }
    if (!mut_rows.empty()) {
      min_up_time_rows_[st_key] = std::move(mut_rows);
    }
  }

  // ── C7: Min down time (at period level) ──
  // Σ_{q=p}^{min(p+DT_periods-1,P)} (1 - u[q]) ≥ DT_periods · w[p]
  // Rearranged: Σ u[q] + DT_periods · w[p] ≤ span
  if (min_down_hours > 0.0 && !ucols.empty() && !wcols.empty()) {
    BIndexHolder<RowIndex> mdt_rows;
    map_reserve(mdt_rows, nperiods);

    const auto& pd = period_real;

    for (size_t p = 0; p < nperiods; ++p) {
      const auto rep_buid = blocks[period_starts[p]].uid();
      const auto wcol_it = wcols.find(rep_buid);
      if (wcol_it == wcols.end()) {
        continue;
      }

      double accum_hours = 0.0;
      size_t dt_periods = 0;
      const size_t dt_limit = cyclic ? nperiods : nperiods - p;
      for (size_t s = 0; s < dt_limit && accum_hours < min_down_hours; ++s) {
        accum_hours += pd[(p + s) % nperiods];
        ++dt_periods;
      }
      if (cyclic && p == 0 && accum_hours < min_down_hours - 1e-9) {
        SPDLOG_WARN(
            "Commitment {}: min_down_time {} h ≥ cycle length {} h — "
            "capped at the cycle",
            commitment().name,
            min_down_hours,
            accum_hours);
      }
      if (dt_periods <= 1) {
        continue;
      }

      const auto span = dt_periods;
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = MinDownTimeName,
              .variable_uid = cuid,
              .context =
                  make_block_context(scenario.uid(), stage.uid(), rep_buid),
          }
              .less_equal(static_cast<double>(span));
      // Σ u[q] + DT_periods · w[p] ≤ span
      for (size_t s = 0; s < dt_periods; ++s) {
        const auto q = (p + s) % nperiods;
        const auto q_buid = blocks[period_starts[q]].uid();
        const auto ucol_it = ucols.find(q_buid);
        if (ucol_it != ucols.end()) {
          row[ucol_it->second] = 1.0;
        }
      }
      row[wcol_it->second] = static_cast<double>(dt_periods);
      mdt_rows[rep_buid] = lp.add_row(std::move(row));
    }
    if (!mdt_rows.empty()) {
      min_down_time_rows_[st_key] = std::move(mdt_rows);
    }
  }
}

void CommitmentLP::add_startup_type_guards(
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    BlockUid rep_buid,
    const std::array<ColIndex, 3>& type_cols,
    std::span<const StartLookBack> back,
    std::size_t hot_periods)
{
  // The tier rows C9 / C10 only say that a hot (warm) start needs a stop
  // in its window; a colder type stays allowed, which is harmless for a
  // cost that grows with the offline time but not for a minimum up time.
  // The type is the one of the LAST stop, so a stop w_q in the hot window
  // excludes warm and cold, one in the warm window excludes cold:
  //   y_warm + y_cold + Σ_{q ∈ Q} w_q ≤ 1   Q ⊂ hot window
  //            y_cold + Σ_{q ∈ Q} w_q ≤ 1   Q ⊂ warm window
  // One row takes a run Q of consecutive periods with at most one stop
  // (two stops are at least min down + shortest min up time apart, and
  // never in adjacent periods), so the windows need few rows.
  const auto& uc = commitment();
  double apart = uc.min_down_time.value_or(0.0);
  {
    const auto times = uc.min_up_times();
    apart += std::min({times[0].value_or(0.0),
                       times[1].value_or(0.0),
                       times[2].value_or(0.0)});
  }
  constexpr double apart_tol = 1e-6;
  int extra = 0;
  const auto add_window =
      [&](std::size_t first, std::size_t last, bool warm_excluded)
  {
    std::size_t s = first;
    while (s < last) {
      auto row =
          SparseRow {
              .pin_scale = true,  // pure commitment logic
              .class_name = Element::class_name.full_name(),
              .constraint_name = StartupTypeGuardName,
              .variable_uid = uid(),
              .context = make_block_context(
                  scenario.uid(), stage.uid(), rep_buid, extra),
          }
              .less_equal(1.0);
      row[type_cols[2]] = 1.0;
      if (warm_excluded) {
        row[type_cols[1]] = 1.0;
      }
      // Hours between the start of the period and that of the run's first
      // (nearest) one.
      double dist = 0.0;
      const std::size_t run = s;
      for (; s < last; ++s) {
        if (s > run) {
          dist += back[s].hours;
        }
        if (s > run + 1 && dist >= apart - apart_tol) {
          break;  // a second stop fits from here on: next run
        }
        if (const auto wcol = back[s].wcol) {
          row[*wcol] = 1.0;
        }
      }
      std::ignore = lp.add_row(std::move(row));
      ++extra;
    }
  };
  add_window(0, hot_periods, true);
  add_window(hot_periods, back.size(), false);
}

void CommitmentLP::add_min_up_by_type_rows(
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    std::span<const size_t> period_starts,
    std::span<const double> period_real,
    const BIndexHolder<ColIndex>& ucols,
    std::span<const CommitmentCrossPeriod> history,
    bool cyclic)
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto& blocks = stage.blocks();
  const auto nperiods = period_starts.size();
  const auto times = commitment().min_up_times();

  // Hot / warm / cold start columns of every period of the stage.
  std::vector<std::array<ColIndex, 3>> type_cols;
  type_cols.reserve(nperiods);
  for (const auto pstart : period_starts) {
    const auto buid = blocks[pstart].uid();
    type_cols.push_back({
        hot_start_cols_.at(st_key).at(buid),
        warm_start_cols_.at(st_key).at(buid),
        cold_start_cols_.at(st_key).at(buid),
    });
  }

  // u_p − Σ_k Σ_{s : hours(s → p) < T_k} y_{k,s} ≥ 0: a start of type k
  // keeps the unit on over every period that begins less than T_k hours
  // after it.  At most one of the starts in the row can be 1 (the first
  // one forbids the next until its window has passed), so one row per
  // period replaces one per start and it is the tight form of Rajan &
  // Takriti (2005), split by start type.
  BIndexHolder<RowIndex> rows;
  map_reserve(rows, nperiods);
  for (std::size_t p = 0; p < nperiods; ++p) {
    const auto buid = blocks[period_starts[p]].uid();
    auto row =
        SparseRow {
            .class_name = Element::class_name.full_name(),
            .constraint_name = MinUpTimeName,
            .variable_uid = uid(),
            .context = make_block_context(scenario.uid(), stage.uid(), buid),
        }
            .greater_equal(0.0);
    row[ucols.at(buid)] = 1.0;
    const std::size_t in_stage = cyclic ? nperiods - 1 : p;
    const std::size_t max_back = in_stage + (cyclic ? 0 : history.size());
    bool binding = false;
    for (std::size_t k = 0; k < times.size(); ++k) {
      row[type_cols[p][k]] = -1.0;
      const double limit = times.at(k).value_or(0.0) - commitment_carry_tol;
      double hours = 0.0;  // from the start of period p − s to period p
      for (std::size_t s = 1; s <= max_back; ++s) {
        const auto q = (p + nperiods - std::min(s, in_stage)) % nperiods;
        const auto* earlier =
            s > in_stage ? &history[history.size() - (s - in_stage)] : nullptr;
        hours += earlier != nullptr ? earlier->hours : period_real[q];
        if (hours >= limit) {
          break;
        }
        if (earlier == nullptr) {
          row[type_cols[q][k]] = -1.0;
          binding = true;
        } else if (earlier->start_type_cols) {
          row[(*earlier->start_type_cols)[k]] = -1.0;
          binding = true;
        }
      }
    }
    // Only the start of the period itself: v ≤ u, implied by C1 and C3.
    if (binding) {
      rows[buid] = lp.add_row(std::move(row));
    }
  }
  if (!rows.empty()) {
    min_up_time_rows_[st_key] = std::move(rows);
  }

  // The next linked stage continues the windows of this one.
  if (const auto it = cross_tails_.find(st_key); it != cross_tails_.end()) {
    auto& kept = it->second.history;
    for (std::size_t p = nperiods, i = kept.size(); p > 0 && i > 0; --p, --i) {
      kept[i - 1].start_type_cols = type_cols[p - 1];
    }
  }
}

const CommitmentCrossTail* CommitmentLP::cross_stage_prev(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage) const
{
  const auto [prev, prev_phase] = sc.simulation().prev_stage(stage);
  if (prev == nullptr || prev_phase != nullptr || !prev->is_chronological()) {
    return nullptr;  // horizon start, or a phase boundary (another LP)
  }
  const auto it = cross_tails_.find({scenario.uid(), prev->uid()});
  return it != cross_tails_.end() ? &it->second : nullptr;
}

double CommitmentLP::carry_in_hours(const SystemContext& sc,
                                    const StageLP& stage,
                                    const CommitmentCrossTail* prev) const
{
  if (!stage.is_chronological() || commitment().is_cyclic()) {
    return 0.0;
  }
  if (prev != nullptr) {
    return prev->carry_left;  // the linked (or off) stage before
  }
  // Only the horizon start opens the window: a phase boundary or an
  // unlinked stage restarts from `initial_status` without it.
  const auto [prev_stage, prev_phase] = sc.simulation().prev_stage(stage);
  return prev_stage == nullptr ? commitment().initial_carry_hours() : 0.0;
}

double CommitmentLP::carry_left_out_of_service(const SystemContext& sc,
                                               const StageLP& stage,
                                               const CommitmentCrossTail* prev)
{
  const double carry = carry_in_hours(sc, stage, prev);
  if (carry <= commitment_carry_tol) {
    return 0.0;
  }
  const auto& blocks = stage.blocks();
  if (commitment().initial_status.value_or(0.0) >= 0.5) {
    if (!blocks.empty()) {
      warn_carry_cut(stage,
                     blocks,
                     0,
                     carry,
                     "the unit is out of service over the whole stage");
    }
    return 0.0;
  }
  double hours = 0.0;
  for (const auto& block : blocks) {
    hours += stage.real_duration(block);
  }
  return std::max(0.0, carry - hours);
}

void CommitmentLP::warn_carry_cut(const StageLP& stage,
                                  std::span<const BlockLP> blocks,
                                  std::size_t first,
                                  double hours_left,
                                  std::string_view why)
{
  if (carry_warned_) {
    return;
  }
  carry_warned_ = true;
  // Last block of the stage still inside the cut window.
  auto last = first;
  double t = 0.0;
  for (auto i = first; i < blocks.size(); ++i) {
    if (t >= hours_left - commitment_carry_tol) {
      break;
    }
    last = i;
    t += stage.real_duration(blocks[i]);
  }
  const auto& c = commitment();
  const bool on = c.initial_status.value_or(0.0) >= 0.5;
  SPDLOG_WARN(
      "Commitment '{}': initial_status {} with initial_hours {} h < {} {} h "
      "keeps the unit {} for {} more h, but {} — the carry-over window is "
      "cut at stage {} blocks {}..{} (explicit data wins)",
      c.name,
      on ? 1 : 0,
      std::abs(c.initial_hours.value_or(0.0)),
      on ? "min_up_time" : "min_down_time",
      (on ? c.initial_min_up_time() : c.min_down_time).value_or(0.0),
      on ? "ON" : "OFF",
      hours_left,
      why,
      stage.uid(),
      blocks[first].uid(),
      blocks[last].uid());
}

namespace
{
/// Reasons a commitment's prohibited zones are not emitted, each logged
/// once per run (INFO).
enum class ZoneSkip : std::uint8_t
{
  option_off = 0,
  not_generator,
  non_chronological,
  relaxed,
  power_based,
  decomposition,
  count_,
};

std::array<std::atomic<bool>, static_cast<std::size_t>(ZoneSkip::count_)>&
zone_skip_logged() noexcept
{
  static std::array<std::atomic<bool>,
                    static_cast<std::size_t>(ZoneSkip::count_)>
      flags {};
  return flags;
}

/// Lower bound below which a band end counts as zero (no coefficient).
constexpr double zone_coef_tol = 1e-12;
}  // namespace

bool CommitmentLP::zones_apply(const SystemContext& sc,
                               const StageLP& stage,
                               bool chronological,
                               bool is_relax,
                               bool power_based,
                               bool has_generator) const
{
  const auto& zones = commitment().prohibited_zones;
  if (zones.empty()) {
    return false;
  }
  const auto method = sc.options().method_type_enum();
  std::optional<std::pair<ZoneSkip, std::string_view>> skip;
  if (!sc.options().use_prohibited_zones()) {
    skip = {ZoneSkip::option_off, "model_options.use_prohibited_zones = false"};
  } else if (!has_generator || !commitment().targets_generator()) {
    skip = {ZoneSkip::not_generator,
            "the commitment gates no single Generator"};
  } else if (method == MethodType::sddp || method == MethodType::cascade) {
    skip = {ZoneSkip::decomposition,
            "method sddp / cascade: no integer commitment there"};
  } else if (!chronological) {
    skip = {ZoneSkip::non_chronological, "non-chronological stage"};
  } else if (is_relax) {
    skip = {ZoneSkip::relaxed,
            "relaxed commitment (relax, continuous phase or --no-mip)"};
  } else if (power_based) {
    skip = {ZoneSkip::power_based,
            "power-based UC formulation (energy_block only)"};
  }
  if (!skip) {
    return true;
  }
  auto& flag = zone_skip_logged()[static_cast<std::size_t>(skip->first)];
  if (!flag.exchange(true, std::memory_order_relaxed)) {
    SPDLOG_INFO(
        "Commitment '{}': prohibited operating zones not emitted on stage {} "
        "({}); the unit runs in [pmin, pmax].  Logged once per run for this "
        "reason.",
        commitment().name,
        stage.uid(),
        skip->second);
  }
  return false;
}

void CommitmentLP::add_zone_block(SystemContext& sc,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  LinearProblem& lp,
                                  BlockUid buid,
                                  std::pair<ColIndex, ColIndex> gen_and_status,
                                  std::pair<double, double> range,
                                  std::map<BlockUid, ZoneBlock>& zones)
{
  const auto [gcol, ucol] = gen_and_status;
  const auto [pmin, pmax] = range;
  // A degenerate range (unit out, pmax = pmin) has no zone to avoid.
  if (pmax - pmin <= 1e-9) {
    return;
  }
  const auto bands =
      allowed_operating_bands(pmin, pmax, commitment().prohibited_zones);
  // The zones leave the whole range: nothing to emit.
  if (bands.size() == 1 && bands.front().lower - pmin <= 1e-9
      && pmax - bands.front().upper <= 1e-9)
  {
    return;
  }
  const auto cname = Element::class_name;
  const auto cuid = uid();
  const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);

  // No band left: the unit cannot run in this block (u = 0).
  if (bands.empty()) {
    SPDLOG_WARN(
        "Commitment '{}': the prohibited zones cover the whole range [{}, {}] "
        "MW at stage {} block {}: the unit is kept off there",
        commitment().name,
        pmin,
        pmax,
        stage.uid(),
        buid);
    auto row =
        SparseRow {
            .class_name = cname,
            .constraint_name = ZoneSelectName,
            .variable_uid = cuid,
            .context = ctx,
        }
            .less_equal(0.0);
    row[ucol] = 1.0;
    std::ignore = lp.add_row(std::move(row));
    return;
  }

  ZoneBlock zb {
      .ucol = ucol,
      .ycols = {},
      .lower = {},
      .upper = {},
      .upper_row = {},
      .lower_row = {},
  };
  for (const auto& band : bands) {
    zb.lower.push_back(band.lower);
    zb.upper.push_back(band.upper);
  }
  // Several bands: one band binary y_k per block, Σ_k y_k = u.  One
  // (narrowed) band: u itself selects it.
  if (bands.size() > 1) {
    const std::array<BlockUid, 1> blk {buid};
    auto sel =
        SparseRow {
            .class_name = cname,
            .constraint_name = ZoneSelectName,
            .variable_uid = cuid,
            .context = ctx,
        }
            .equal(0.0);
    for (std::size_t k = 0; k < bands.size(); ++k) {
      const auto name = ZoneBandNames.at(k);
      const auto ycol =
          sc.add_integer_col(lp,
                             IntegerVariable::key(scenario,
                                                  stage,
                                                  Element::class_name,
                                                  cuid,
                                                  name,
                                                  IntegerScope::Block,
                                                  buid),
                             SparseCol {
                                 .lowb = 0.0,
                                 .uppb = 1.0,
                                 .pin_scale = true,
                                 .class_name = cname,
                                 .variable_name = name,
                                 .variable_uid = cuid,
                                 .context = ctx,
                             },
                             IntegerDomain::Binary,
                             IntegerScope::Block,
                             buid,
                             std::span<const BlockUid> {blk});
      zb.ycols.push_back(ycol);
      sel[ycol] = 1.0;
    }
    sel[ucol] = -1.0;
    std::ignore = lp.add_row(std::move(sel));
  }

  // Band envelope: L_k·y_k ≤ p ≤ U_k·y_k summed over k (exact for
  // integer y; with one interval per band it is also the convex hull of
  // the disjunction for one block).
  const auto envelope = [&](std::string_view name,
                            const std::vector<double>& ends,
                            bool upper_side)
  {
    auto row = SparseRow {
        .class_name = cname,
        .constraint_name = name,
        .variable_uid = cuid,
        .context = ctx,
    };
    if (upper_side) {
      row.less_equal(0.0);
    } else {
      row.greater_equal(0.0);
    }
    row[gcol] = 1.0;
    if (zb.ycols.empty()) {
      row[ucol] = -ends.front();
    } else {
      for (std::size_t k = 0; k < ends.size(); ++k) {
        if (std::abs(ends[k]) > zone_coef_tol) {
          row[zb.ycols[k]] = -ends[k];
        }
      }
    }
    return lp.add_row(std::move(row));
  };
  zb.upper_row = envelope(ZoneUpperName, zb.upper, true);
  zb.lower_row = envelope(ZoneLowerName, zb.lower, false);
  zones.emplace(buid, std::move(zb));
}

void CommitmentLP::add_zone_reserve_rows(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    std::optional<ColIndex> capacity_col,
    const std::map<BlockUid, ZoneBlock>& zones)
{
  if (zones.empty()) {
    return;
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  auto& up_rows = zone_upper_rows_[st_key];
  auto& lo_rows = zone_lower_rows_[st_key];
  for (const auto& [buid, zb] : zones) {
    up_rows[buid] = zb.upper_row;
    lo_rows[buid] = zb.lower_row;
  }
  const auto band_terms =
      [](SparseRow& row, const ZoneBlock& zb, const std::vector<double>& ends)
  {
    if (zb.ycols.empty()) {
      row[zb.ucol] = -ends.front();
      return;
    }
    for (std::size_t k = 0; k < ends.size(); ++k) {
      if (std::abs(ends[k]) > zone_coef_tol) {
        row[zb.ycols[k]] = -ends[k];
      }
    }
  };
  // Copy of a gated provision row without the status / capacity terms:
  // p ± Σ r (the headroom side of the row).
  const auto copy_terms = [&](SparseRow& row, RowIndex src, ColIndex ucol)
  {
    for (const auto& [col, coef] : lp.row_at(src).cmap) {
      if (col != ucol && (!capacity_col || col != *capacity_col)) {
        row[col] = coef;
      }
    }
  };
  for (const auto& rprov : sc.elements<ReserveProvisionLP>()) {
    if (!rprov.has_generator()
        || sc.element_index(rprov.generator_sid()) != generator_index_)
    {
      continue;
    }
    for (const auto& [buid, zb] : zones) {
      const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
      if (const auto urow =
              rprov.lookup_up_provision_row(scenario, stage, buid))
      {
        auto row =
            SparseRow {
                .class_name = ReserveProvisionLP::Element::class_name,
                .constraint_name = ZoneUpProvisionName,
                .variable_uid = rprov.uid(),
                .context = ctx,
            }
                .less_equal(0.0);
        copy_terms(row, *urow, zb.ucol);
        band_terms(row, zb, zb.upper);
        std::ignore = lp.add_row(std::move(row));
      }
      if (const auto drow =
              rprov.lookup_dn_provision_row(scenario, stage, buid))
      {
        auto row =
            SparseRow {
                .class_name = ReserveProvisionLP::Element::class_name,
                .constraint_name = ZoneDnProvisionName,
                .variable_uid = rprov.uid(),
                .context = ctx,
            }
                .greater_equal(0.0);
        copy_terms(row, *drow, zb.ucol);
        band_terms(row, zb, zb.lower);
        std::ignore = lp.add_row(std::move(row));
      }
    }
  }
}

std::size_t CommitmentLP::block_note_count() noexcept
{
  return commitment_lp_block_note_hits().load(std::memory_order_relaxed);
}

}  // namespace gtopt
