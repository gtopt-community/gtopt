/**
 * @file      sddp_cut_sign_check.hpp
 * @brief     Cheap sign check of the volume-like coefficients of SDDP cuts
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Owner decision 2026-12-22: after each backward pass, and at the end of
 * each solve (one cascade level or the whole run), warn when an
 * optimality cut has a coefficient of the "wrong" sign on a volume-like
 * state: more stored volume / energy should mean a lower or equal
 * future cost.
 *
 * ## Sign convention of the cut rows
 *
 * `build_benders_cut_physical` (benders_cut.cpp) builds the physical row
 *
 *     α  ≥  z  +  Σ_i rc_i · (x_i − v̂_i)
 *
 * and stores it as the `≥` row
 *
 *     1 · α  +  Σ_i (−rc_i) · x_i  ≥  z − Σ_i rc_i · v̂_i
 *
 * i.e. `row[alpha_col] = 1`, `row[source_col_i] = −rc_i` with `rc_i` the
 * PHYSICAL reduced cost of the target phase's dependent (incoming-state)
 * column `rc_LP · scale_objective / col_scale` [objective currency per
 * physical state unit].  `rc_i` is the subgradient of the future cost
 * with respect to the state:
 *
 *     d(α)/d(x_i)  =  rc_i  =  −row[x_i] / row[α]
 *
 * (the α coefficient is 1 on a local cut; the `one_phi` broadcast and
 * cut sharing scale every non-α coefficient by a positive weight, which
 * keeps the sign).  `StoredCut::coefficients` is a copy of that physical
 * row (`SceneCutStore::store` reads `cut.cmap` before any LP scaling;
 * `add_cut_row` takes the row by const reference), so the check reads
 * the physical slopes directly from the cut store.  The text cut export
 * (`stored_cuts_to_table`, cut_audit_lp.cpp) uses the same arithmetic:
 * `coef = −row[x] / row[α]`, file row `α ≥ rhs + Σ coef · x`.
 *
 * Expected sign on a volume-like state: `d(α)/d(x) ≤ 0`, i.e.
 * `row[x] ≥ 0` in the stored row.  A positive slope means "more stored
 * volume costs more later": legitimate for an up-counter (a VolumeRight
 * with `reset_value`, the cumulative stock of an EmissionZone) or for a
 * full reservoir that must spill at a cost, suspicious otherwise
 * (degenerate duals, wrong sign in an element's balance row).  A slope
 * no larger than the state's own physical spill / forfeit cost per unit
 * (`CutSignState::expected_bound`) is classified "spill-cost bound
 * (expected)" and logged at INFO, apart from the WARN list.
 *
 * ## Units
 *
 * The slope is in objective currency per physical state unit, with the
 * scene probability divided out (as the text cut export does), so the
 * value is the present-value marginal cost of one more unit of state:
 * USD/hm3 for water (Reservoir, VolumeRight), USD/MWh for energy
 * (Battery, thermal / hydrogen / ammonia storage).  Discounting is kept
 * (the cut lives in the present-value objective).
 *
 * ## Cost
 *
 * Only the coefficients of the cuts just added are read: O(nnz) per cut,
 * no solve, no LP access.
 */

#pragma once

#include <cstddef>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/sparse_col.hpp>

namespace gtopt
{

/// Roundoff factor `c` of the sign check: a slope `s` counts as positive
/// only when `s > c · eps · M`, `M` the largest |slope| over the
/// volume-like coefficients of the same cut (c = 1e3, about 2.2e-13
/// relative).  Never a bare eps.
inline constexpr double kCutSignRoundoffFactor = 1e3;

/// Relative tolerance of the spill-cost bound test: a slope `s` is
/// "expected" when `s <= bound · (1 + tol)`.  The slope is a reduced
/// cost, exact only to the solver's dual tolerance (~1e-7..1e-9), so this
/// is not the roundoff floor; 1e-6 relative.
inline constexpr double kCutSignBoundRelTol = 1e-6;

/// Default number of offending states listed in one warning.
inline constexpr std::size_t kCutSignTopStates = 10;

/// One volume-like state, the unit of aggregation of the check.
struct CutSignState
{
  std::string class_name {};  ///< e.g. "Reservoir", "VolumeRight"
  std::string name {};  ///< element name (or "uid<N>")
  std::string attribute {};  ///< state column, e.g. "efin"
  std::string unit {};  ///< physical state unit, e.g. "hm3", "MWh"
  /// Purpose of the state, so the reader can tell an up-counter from a
  /// stock: e.g. "reservoir volume", "up-counter (reset_value)".
  std::string purpose {};
  /// The state's own physical spill / forfeit cost [USD per state unit]:
  /// a positive slope up to it is "spill-cost bound (expected)" — one
  /// more unit of a full stock is spilled (or forfeited) at that price —
  /// and logged at INFO, not WARN.  0 = no such cost (every positive
  /// slope is an offence).  Reservoir: (`spillway_cost` + spill O&M) /
  /// `flow_conversion_rate`; VolumeRight: 0 (`forfeit` is free).
  double expected_bound {0.0};

  /// Aggregation key `Class:name:attribute`.
  [[nodiscard]] std::string key() const;
};

/// Aggregate of one state over the cuts checked.
struct CutSignStateStats
{
  CutSignState state {};
  /// Cut rows with a positive slope d(α)/d(state) above the floor.
  std::size_t count {0};
  /// Cut rows that carry a coefficient on the state (any sign).
  std::size_t seen {0};
  /// Largest positive slope [USD per state unit, unit probability].
  double max_slope {0.0};
  /// Cut rows with a positive slope within `state.expected_bound`
  /// ("spill-cost bound (expected)"; not counted in `count`).
  std::size_t expected {0};
  /// Largest such slope [USD per state unit, unit probability].
  double max_expected_slope {0.0};
};

/// Physical unit of the state of a volume-like element class
/// (`hm3` water, `MWh` energy, `m3` fuel tanks, `t` coal, `tCO2`
/// allowances / emissions); `unit` when unknown.
[[nodiscard]] std::string_view cut_sign_state_unit(
    std::string_view class_name) noexcept;

/// Default purpose label of a volume-like element class.
[[nodiscard]] std::string_view cut_sign_state_purpose(
    std::string_view class_name) noexcept;

/// True when @p col_name is the end-of-phase stock column of a
/// StorageLP element (`efin`), the volume-like states of the check.
[[nodiscard]] bool cut_sign_volume_like(std::string_view col_name) noexcept;

/// Per-cut classification result.
struct CutSignCutResult
{
  bool checked {false};  ///< false: no usable α coefficient (skipped)
  int volume_coefficients {0};  ///< volume-like coefficients read
  int positive {0};  ///< of which with a positive slope above the bound
  int expected {0};  ///< of which positive, within the spill-cost bound
  double floor {0.0};  ///< roundoff floor applied [USD per unit]
};

/// Accumulates the sign check over a set of cuts (one iteration, or a
/// whole solve via `merge`).
class CutSignReport
{
public:
  /// Column of a phase LP → index into `states()` (see `add_state`).
  using ColumnMap = std::unordered_map<ColIndex, std::size_t>;

  CutSignReport() = default;
  explicit CutSignReport(double roundoff_factor)
      : m_roundoff_factor_(roundoff_factor)
  {
  }

  /// Register a state (deduplicated by `CutSignState::key`) and return
  /// its index, to be stored in a `ColumnMap`.
  std::size_t add_state(const CutSignState& state);

  /// Classify one stored optimality cut `Σ a_j x_j ≥ b` (physical row).
  ///
  /// @param coefficients (column, a_j) pairs of the row
  /// @param alpha_col    future-cost column of the row (`pivot_col`)
  /// @param columns      volume-like state columns of the row's phase
  /// @param probability  scene probability folded into the row (> 0),
  ///                     divided out of the reported slopes; ≤ 0 = 1
  ///
  /// The slope of column j is `s_j = −a_j / a_α`.  The floor is
  /// `roundoff_factor · eps · max_j |s_j|` over the volume-like
  /// coefficients of the row.  A volume-like `s_j` above the floor is
  /// "expected" when `s_j / probability` is within the state's
  /// `expected_bound` (relative roundoff allowed), an offence otherwise.
  /// A row without a positive finite α coefficient is skipped.
  CutSignCutResult add_cut(
      std::span<const std::pair<ColIndex, double>> coefficients,
      ColIndex alpha_col,
      const ColumnMap& columns,
      double probability = 1.0);

  /// Fold @p other (states by key) into this report.
  void merge(const CutSignReport& other);

  /// Forget every cut and state.
  void clear() noexcept;

  [[nodiscard]] const auto& states() const noexcept { return m_states_; }
  [[nodiscard]] std::size_t cuts_checked() const noexcept
  {
    return m_cuts_checked_;
  }
  [[nodiscard]] std::size_t cuts_skipped() const noexcept
  {
    return m_cuts_skipped_;
  }
  /// Cuts with at least one offending volume-like coefficient.
  [[nodiscard]] std::size_t cuts_flagged() const noexcept
  {
    return m_cuts_flagged_;
  }
  [[nodiscard]] std::size_t coefficients_checked() const noexcept
  {
    return m_coefficients_checked_;
  }
  [[nodiscard]] std::size_t coefficients_flagged() const noexcept
  {
    return m_coefficients_flagged_;
  }
  /// Cuts with at least one coefficient within the spill-cost bound.
  [[nodiscard]] std::size_t cuts_expected() const noexcept
  {
    return m_cuts_expected_;
  }
  [[nodiscard]] std::size_t coefficients_expected() const noexcept
  {
    return m_coefficients_expected_;
  }
  /// No offence above the spill-cost bounds (expected slopes allowed).
  [[nodiscard]] bool clean() const noexcept { return m_cuts_flagged_ == 0; }

  /// Offending states (count > 0), most offences first, then largest
  /// slope; at most @p top_n (0 = all).
  [[nodiscard]] std::vector<CutSignStateStats> offenders(
      std::size_t top_n = 0) const;

  /// Number of states with at least one offence.
  [[nodiscard]] std::size_t offending_states() const noexcept;

  /// States with slopes within their spill-cost bound (expected > 0),
  /// most first; at most @p top_n (0 = all).
  [[nodiscard]] std::vector<CutSignStateStats> expected_states(
      std::size_t top_n = 0) const;

  /// One-line text: the summary when clean, else the counts and the top
  /// @p top_n states with class, purpose, count, max slope and units.
  [[nodiscard]] std::string describe(
      std::size_t top_n = kCutSignTopStates) const;

  /// One-line text of the "spill-cost bound (expected)" slopes (logged
  /// at INFO); empty when there are none.
  [[nodiscard]] std::string describe_expected(
      std::size_t top_n = kCutSignTopStates) const;

private:
  double m_roundoff_factor_ {kCutSignRoundoffFactor};
  std::vector<CutSignStateStats> m_states_ {};
  std::unordered_map<std::string, std::size_t> m_index_ {};
  std::size_t m_cuts_checked_ {0};
  std::size_t m_cuts_skipped_ {0};
  std::size_t m_cuts_flagged_ {0};
  std::size_t m_coefficients_checked_ {0};
  std::size_t m_coefficients_flagged_ {0};
  std::size_t m_cuts_expected_ {0};
  std::size_t m_coefficients_expected_ {0};
};

}  // namespace gtopt
