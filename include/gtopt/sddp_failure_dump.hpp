/**
 * @file      sddp_failure_dump.hpp
 * @brief     SDDP debug dumps of failed apertures and infeasibility loops
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Two diagnostic dumps share one writer (`SddpDumpWriter`):
 *
 *  - **aperture failures** (`sddp_options.aperture_failure_dump`): a
 *    backward aperture that left no valid cut (timed out, abandoned or
 *    non-optimal after the rescue, proven infeasible without a feasibility
 *    cut) gets its clone saved exactly as solved — aperture bounds / RHS,
 *    fixed trial state, installed cuts — to
 *    `<log_directory>/aperture_failures/i<it>_s<scene>_p<phase>_a<ap>.lp.zst`
 *    with a JSON sidecar (kind, solver, status, trial state, ...).
 *    Capped by `aperture_failure_dump_max`, counted separately for the
 *    apertures that left no valid cut and (`all`) the proven-infeasible
 *    ones that were cut: hundreds of cut apertures in the first
 *    iterations can no longer use up the budget of the dropped ones.
 *  - **infeasibility loops** (`sddp_options.infeasibility_dump_after`): a
 *    (scene, phase) that keeps producing forward elastic events, or a
 *    (scene, phase, aperture) that keeps being proven infeasible, after
 *    T = ceil(k·M) events (M = the state variables coupling into the
 *    phase, k = `infeasibility_dump_factor`; or an explicit T) is dumped
 *    at T, 2T, 3T, ... to
 *    `<log_directory>/infeasibility_loops/<pass>_s<scene>_p<phase>[_a<ap>]/`:
 *    the LP, the trial state, the feasibility cuts installed on the source
 *    phase with their violation by the trial state and (CPLEX) the
 *    conflict refiner output.  Only the first and the latest K-1 dumps of
 *    a key are kept (`infeasibility_dump_keep`), and the run's total is
 *    capped by count and bytes.
 *
 * Every file goes through the file layer (compressed LP via
 * `LinearInterface::write_lp`, sidecars via `fio::write_atomic`), is
 * skipped in confidential mode and when the volume has less than
 * max(5 GiB, 5 %) free, and never throws: a failed dump logs a WARNING
 * and the run continues.  Thread-safe: apertures and scenes dump in
 * parallel.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtopt/file_io.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class LinearInterface;

// ─── Sidecar records (JSON through daw_json_link) ──────────────────────────

/// One state variable of the trial point.
struct LoopStateValue
{
  std::string name {};  ///< `<Class>.<col>` (e.g. `Reservoir.efin`)
  int uid {0};
  double value {0.0};  ///< physical units of the state column
  double low {0.0};
  double upp {0.0};
};

/// Sidecar of an aperture-failure dump.
struct ApertureFailureRecord
{
  /// `timed_out` (an aperture whose first solve hit `aperture_timeout`;
  /// one the elastic retry gave a cut is dumped under `all` only, see
  /// `elastic_retry`), `timed_out_after_rescue`, `abandoned`,
  /// `non_optimal`, `abandoned_after_rescue`, `non_optimal_after_rescue`,
  /// `infeasible_no_fcut`, `infeasible`.
  std::string kind {};
  std::string solver {};
  int status {0};
  double solve_s {0.0};
  double limit_s {0.0};
  /// Time limit the aperture's first solve ran with: `limit_s`, or the
  /// adaptive warm limit of `aperture_timeout_barrier_factor` (k x the
  /// cell's cold barrier + crossover time, capped by `limit_s`).
  double effective_limit_s {0.0};
  int iteration {0};
  int scene {0};
  int phase {0};
  int aperture {0};
  /// `none` or `numerics`; empty when no rescue applies.
  std::string rescue {};
  /// Why no feasibility cut was built (`infeasible_no_fcut`), else empty.
  std::string fcut_failure {};
  /// A timed-out aperture (`kind = timed_out`) under
  /// `aperture_timeout_retry = elastic`: what the elastic retry gave —
  /// `value_cut` (zero slack, valued like a solved aperture),
  /// `feasibility_cut` (positive slack, feasibility cut built),
  /// `infeasible_no_fcut` (positive slack, no feasibility cut) or
  /// `failed` (the elastic solve failed / timed out; dropped).  Empty when
  /// no elastic retry ran.
  std::string elastic_retry {};
  /// Wall seconds of the elastic retry (0 when none ran).
  double elastic_retry_s {0.0};
  /// LP solves of the elastic retry: 1 (one cold barrier + crossover);
  /// 0 when it failed or none ran.
  int elastic_retry_solves {0};
  std::string lp_file {};
  SolverOptions solver_options {};
  /// The trial state fixed in the aperture LP (the state links coupling
  /// into the phase, physical units, with the source column bounds).
  std::vector<LoopStateValue> trial_state {};
  /// Proven infeasibilities of the (scene, phase, aperture) so far,
  /// THIS one included (1 = first); compare with
  /// `aperture_fcut_dump_after` / `aperture_fcut_max_repeats`.
  int infeasible_repeats {0};
};

/// One feasibility cut installed on the source phase.
struct LoopFeasibilityCut
{
  int iteration {0};
  int scene {0};  ///< -1 = shared
  int row {0};
  double rhs {0.0};  ///< `Σ a·x ≥ rhs`
  double activity {0.0};  ///< `Σ a·x` at the trial state
  bool violated {false};  ///< activity < rhs (tolerance 1e-6 relative)
  /// The coefficients whose column is not a state column (activity is
  /// then a partial sum).
  int unknown_columns {0};
  std::vector<std::string> names {};
  std::vector<double> coefficients {};
};

/// Sidecar of an infeasibility-loop dump.
struct InfeasibilityLoopRecord
{
  std::string pass {};  ///< `forward` or `aperture`
  int iteration {0};
  int scene {0};
  int phase {0};
  int aperture {-1};  ///< -1 = no aperture (forward)
  int count {0};  ///< events of this key so far
  int state_dimension {0};  ///< M
  int threshold {0};  ///< T
  std::string solver {};
  std::string lp_file {};
  std::vector<LoopStateValue> trial_state {};
  std::vector<LoopFeasibilityCut> feasibility_cuts {};
  int violated_cuts {0};
  /// Conflict refiner rows (CPLEX); empty when unsupported or off.
  std::vector<std::string> conflict {};
};

/// Sidecar of the source elastic LP added to a forward loop dump: the
/// phase-p elastic clone that generated the feasibility cut(s) of the
/// event, and the cut rows it produced (installed on phase p-1).
struct LoopSourceCuts
{
  std::string elastic_lp_file {};
  std::vector<LoopFeasibilityCut> cuts {};
};

/// Serialize the sidecars (daw_json_link).
[[nodiscard]] std::string to_json_text(const ApertureFailureRecord& r);
[[nodiscard]] std::string to_json_text(const InfeasibilityLoopRecord& r);
[[nodiscard]] std::string to_json_text(const LoopSourceCuts& r);

// ─── Per-iteration aperture failure counters ───────────────────────────────

/// Rescued and dropped apertures of one iteration, by failure kind.
/// Incremented by the aperture result collection (one per (scene, phase)
/// task, several in parallel), read and reset by the backward summary.
struct ApertureFailureStats
{
  std::atomic<int> rescued {0};  ///< rescue solve reached an optimum
  std::atomic<int> timed_out {0};  ///< incl. timed out after elastic
  /// Time-outs resolved by the elastic retry (`aperture_timeout_retry`):
  /// valued by its cut or sent to the feasibility-cut path.
  std::atomic<int> timeout_rescued {0};
  /// Time-outs whose elastic retry failed too (subset of `timed_out`).
  std::atomic<int> timed_out_after_elastic {0};
  std::atomic<int> abandoned {0};  ///< incl. abandoned after the rescue
  std::atomic<int> non_optimal {0};  ///< incl. non-optimal after the rescue
  std::atomic<int> infeasible {0};  ///< proven infeasible, dropped
  /// `aperture_timeout_barrier_factor`: warm aperture solves stopped by
  /// the adaptive limit (k x the cell's barrier reference, below
  /// `aperture_timeout`) ...
  std::atomic<int> adaptive_stops {0};
  /// ... of which the time-out rescue left a valid cut (optimal re-solve
  /// or elastic value cut).
  std::atomic<int> adaptive_rescued {0};
  /// Cold barrier + crossover aperture solves that set or refreshed a
  /// cell's barrier reference.
  std::atomic<int> adaptive_ref_solves {0};
  /// Cells whose apertures ran with the adaptive time-out on but no
  /// barrier reference yet (their warm solves kept `aperture_timeout`).
  std::atomic<int> adaptive_no_ref {0};
  /// `aperture_barrier_after_timeouts`: aperture solves sent straight to
  /// barrier + crossover because their cell reached the count ...
  std::atomic<int> direct_barrier_solves {0};
  /// ... and the cells that had reached it at the end of their apertures.
  std::atomic<int> direct_barrier_cells {0};

  /// Record the adaptive limit of one cell (after its apertures).
  /// Thread-safe.
  void note_adaptive_limit(double limit_s)
  {
    const std::scoped_lock lock(m_limits_mutex_);
    m_adaptive_limits_.push_back(limit_s);
  }

  /// min / median / max of the recorded adaptive limits (seconds).
  struct AdaptiveLimitSummary
  {
    int cells {0};
    double min_s {0.0};
    double median_s {0.0};
    double max_s {0.0};
  };
  [[nodiscard]] AdaptiveLimitSummary adaptive_limit_summary() const
  {
    const std::scoped_lock lock(m_limits_mutex_);
    AdaptiveLimitSummary out;
    if (m_adaptive_limits_.empty()) {
      return out;
    }
    auto v = m_adaptive_limits_;
    std::ranges::sort(v);
    const auto n = v.size();
    out.cells = static_cast<int>(n);
    out.min_s = v.front();
    out.max_s = v.back();
    out.median_s =
        (n % 2U == 1U) ? v[n / 2U] : 0.5 * (v[(n / 2U) - 1U] + v[n / 2U]);
    return out;
  }

  void reset() noexcept
  {
    adaptive_stops.store(0);
    adaptive_rescued.store(0);
    adaptive_ref_solves.store(0);
    adaptive_no_ref.store(0);
    direct_barrier_solves.store(0);
    direct_barrier_cells.store(0);
    {
      const std::scoped_lock lock(m_limits_mutex_);
      m_adaptive_limits_.clear();
    }
    rescued.store(0);
    timed_out.store(0);
    timeout_rescued.store(0);
    timed_out_after_elastic.store(0);
    abandoned.store(0);
    non_optimal.store(0);
    infeasible.store(0);
  }
  [[nodiscard]] int dropped() const noexcept
  {
    return timed_out.load() + abandoned.load() + non_optimal.load()
        + infeasible.load();
  }

private:
  mutable std::mutex m_limits_mutex_;
  std::vector<double> m_adaptive_limits_;
};

// ─── Writer ────────────────────────────────────────────────────────────────

struct SddpDumpConfig
{
  std::filesystem::path log_directory {};
  ApertureFailureDump aperture_mode {ApertureFailureDump::no_cut};
  int max_dumps {20};
  /// 0 = off, < 0 = auto (ceil(factor·M)), > 0 = explicit threshold.
  int loop_after {-1};
  double loop_factor {1.0};
  int loop_keep {3};
  std::uint64_t loop_max_bytes {std::uint64_t {2048} << 20U};
  bool loop_iis {true};
};

/// Content of an infeasibility-loop dump, built by the caller only when
/// `SddpDumpWriter::loop_event` says a dump is due.
struct LoopDumpContent
{
  /// The infeasible LP (non-const: the conflict refiner runs on it).
  LinearInterface* li {nullptr};
  std::vector<LoopStateValue> trial_state {};
  std::vector<LoopFeasibilityCut> feasibility_cuts {};
};

class SddpDumpWriter
{
public:
  SddpDumpWriter() = default;
  SddpDumpWriter(const SddpDumpWriter&) = delete;
  SddpDumpWriter& operator=(const SddpDumpWriter&) = delete;
  SddpDumpWriter(SddpDumpWriter&&) = delete;
  SddpDumpWriter& operator=(SddpDumpWriter&&) = delete;
  ~SddpDumpWriter() = default;

  /// (Re)configure before any task runs; resets every counter (one solve
  /// / cascade level).
  void configure(SddpDumpConfig config);

  [[nodiscard]] const SddpDumpConfig& config() const noexcept
  {
    return m_config_;
  }

  /// Whether a failed aperture gets dumped under the mode: @p no_valid_cut
  /// (timed out, abandoned / non-optimal, infeasible without a
  /// feasibility cut) under `no_cut` and `all`, the rest only under
  /// `all`; under `timed_out` exactly the apertures whose solve hit
  /// `aperture_timeout` (@p timed_out), whatever cut they got.
  [[nodiscard]] bool wants_aperture_dump(bool no_valid_cut,
                                         bool timed_out = false) const noexcept;

  /// Whether a repeat dump (`aperture_fcut_dump_after`) can be written:
  /// a log directory is set (any `aperture_failure_dump` mode but
  /// `timed_out`, which saves time-outs only).
  [[nodiscard]] bool wants_repeat_dump() const noexcept
  {
    return !m_config_.log_directory.empty()
        && m_config_.aperture_mode != ApertureFailureDump::timed_out;
  }

  /// Dump the aperture clone @p li (the LP exactly as solved).  Returns
  /// the LP path, or nullopt when skipped (cap, confidential mode, low
  /// disk) or failed (WARNING logged).  Never throws.
  std::optional<std::filesystem::path> dump_aperture_failure(
      const LinearInterface& li, ApertureFailureRecord record) noexcept;

  /// Threshold T for state dimension @p m (0 = loop dumps off).
  [[nodiscard]] int loop_threshold(int m) const noexcept;

  /// Count one infeasibility of the key; returns the new count when a
  /// dump is due (count is a positive multiple of T), else nullopt.  The
  /// caller then calls `dump_loop`, which logs the WARNING (also when
  /// the caps stop the writing).
  [[nodiscard]] std::optional<int> loop_event(std::string_view pass,
                                              int iteration,
                                              int scene,
                                              int phase,
                                              int aperture,
                                              int state_dimension);

  /// Write an infeasibility-loop dump (after `loop_event` returned a
  /// count) and log its one WARNING.  Returns the dump directory, or
  /// nullopt (not written).  Never throws.
  std::optional<std::filesystem::path> dump_loop(
      InfeasibilityLoopRecord record, const LoopDumpContent& content) noexcept;

  /// Add to the loop dump @p dir (returned by `dump_loop`) the source
  /// elastic LP that generated the event's feasibility cut(s)
  /// (`elastic.lp.zst`) and the cut rows (`cuts.json`: names,
  /// coefficients, rhs, violation at the trial state).  Within the same
  /// byte cap; never throws (WARNING on failure).
  void add_source_elastic(const std::filesystem::path& dir,
                          LinearInterface& elastic,
                          std::vector<LoopFeasibilityCut> cuts) noexcept;

  [[nodiscard]] int aperture_dumps() const noexcept
  {
    return m_aperture_written_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] int loop_dumps() const noexcept
  {
    return m_loop_written_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t loop_bytes() const noexcept
  {
    return m_loop_bytes_.load(std::memory_order_relaxed);
  }

private:
  using LoopKey = std::tuple<std::string, int, int, int>;
  struct LoopState
  {
    int count {0};
    std::optional<std::filesystem::path> first {};
    std::deque<std::filesystem::path> recent {};
  };

  SddpDumpConfig m_config_ {};
  /// Dump slots of apertures that left no valid cut (kind !=
  /// `infeasible`) and of the cut ones (`all` only): separate caps.
  std::atomic<int> m_aperture_claimed_ {0};
  std::atomic<int> m_aperture_cut_claimed_ {0};
  std::atomic<int> m_aperture_written_ {0};
  std::atomic<bool> m_aperture_cap_warned_ {false};
  std::atomic<bool> m_aperture_cut_cap_warned_ {false};
  std::atomic<int> m_loop_claimed_ {0};
  std::atomic<int> m_loop_written_ {0};
  std::atomic<std::uint64_t> m_loop_bytes_ {0};
  std::atomic<bool> m_loop_cap_warned_ {false};
  std::mutex m_loop_mutex_ {};
  std::map<LoopKey, LoopState> m_loops_ {};
};

/// Whether @p space leaves room for a debug dump: at least
/// max(5 GiB, 5 % of the capacity) available.
[[nodiscard]] constexpr bool dump_space_ok(const fio::DiskSpace& space) noexcept
{
  constexpr std::uint64_t min_free = std::uint64_t {5} << 30U;  // 5 GiB
  const auto need = std::max(min_free, space.capacity_bytes / 100U * 5U);
  return space.available_bytes >= need;
}

/// Whether the volume holding @p dir has room for a dump
/// (`dump_space_ok`; statvfs through fio, unknown = room).  Logs a
/// WARNING when not.
[[nodiscard]] bool dump_disk_has_room(const std::filesystem::path& dir);

namespace sddp_dump_detail
{
/// Test seam: report @p space instead of the volume's (nullopt = real).
void set_disk_space_override(std::optional<fio::DiskSpace> space) noexcept;
}  // namespace sddp_dump_detail

}  // namespace gtopt
