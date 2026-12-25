/**
 * @file      head_factor_link.hpp
 * @brief     A hydro conversion coefficient that depends on a reservoir
 *            volume: shared engine of ReservoirProductionFactor and the
 *            hydro OperatingMap hosts
 * @date      Fri Dec 18 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A turbine converts water to power at `eff·pf(V)·q`, a pump power to
 * water at `pf(V)/eff·q`, where `pf` depends on the head, i.e. on the
 * volume `V` of a reservoir (and, for a hill chart, on the unit's own
 * flow `q`).  The curve comes from a `ReservoirProductionFactor`
 * (min of lines, `SegmentHeadCurve`) or from an `OperatingMap` table
 * (`OperatingMapLP`).  `HeadFactorLink` owns the LP side, which is the
 * same for both (formulation §5.10, `production_factor_mode`):
 *
 * - `fixed`: the build-time coefficient stays;
 * - `iterative`: `update_lp` writes `∓k·pf(V0[, q0])` on the flow
 *   column of the conversion row, `V0 = (vini + vfin)/2` of the last
 *   solve (`k` = turbine efficiency, or 1/efficiency for a pump);
 * - `taylor` (turbine only): the conversion row becomes `gen ≤ …` with
 *   the first-order plane of `pf(V, q)·q` at `(V0, q0)` on the
 *   reservoir's `eini` / `efin` columns, plus the guard row
 *   `gen ≤ eff·pf_max·q` (`head_cap`):
 *   ```text
 *   gen − eff·(pf0 + q0·∂pf/∂q)·q − ½·eff·q0·∂pf/∂V·(eini + efin)
 *       ≤ −eff·q0·∂pf/∂V·V0 − eff·q0²·∂pf/∂q
 *   ```
 *   With no flow dependence this is exactly the RPF `taylor` row.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

#include <gtopt/fmap.hpp>
#include <gtopt/hydro_factor_gap.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/update_context.hpp>

namespace gtopt
{

class LinearInterface;
class LinearProblem;
class PumpLP;
class ReservoirLP;
class ScenarioLP;
class StageLP;
class SystemContext;
class SystemLP;
class TurbineLP;

/**
 * @brief A conversion factor `pf(V, q)` of a reservoir volume `V` [hm³]
 *        and, optionally, the unit's own flow `q` [m³/s].
 */
class HeadFactorCurve
{
public:
  HeadFactorCurve() = default;
  HeadFactorCurve(const HeadFactorCurve&) = default;
  HeadFactorCurve(HeadFactorCurve&&) = default;
  HeadFactorCurve& operator=(const HeadFactorCurve&) = default;
  HeadFactorCurve& operator=(HeadFactorCurve&&) = default;
  virtual ~HeadFactorCurve() = default;

  /// `pf(V, q)`.
  [[nodiscard]] virtual double value(double volume, double flow) const = 0;
  /// `∂pf/∂V` at `(V, q)`; at a kink the smaller one-sided slope (the
  /// conservative super-gradient, least head value).
  [[nodiscard]] virtual double volume_slope(double volume,
                                            double flow) const = 0;
  /// `∂pf/∂q` at `(V, q)` (0 without a flow axis).
  [[nodiscard]] virtual double flow_slope(double /*volume*/,
                                          double /*flow*/) const
  {
    return 0.0;
  }
  /// Largest `pf` for `V ∈ [lo, hi]` (and any flow).
  [[nodiscard]] virtual double max_value(double lo, double hi) const = 0;
  /// Largest volume breakpoint (`lowest()` when there is none): the
  /// upper end of the guard's range when `efin` has no finite bound.
  [[nodiscard]] virtual double max_breakpoint() const = 0;
  /// True when `pf` varies with `V` (else the taylor guard is not added).
  [[nodiscard]] virtual bool has_volume_slope() const = 0;
  /// True when `pf` varies with `q` (the flow of the last solve is then
  /// tracked by `iterative` too).
  [[nodiscard]] virtual bool depends_on_flow() const { return false; }
};

/// The `ReservoirProductionFactor` curve: `min_i (c_i + s_i·(V − v_i))`.
class SegmentHeadCurve final : public HeadFactorCurve
{
public:
  explicit SegmentHeadCurve(
      const std::vector<ProductionFactorSegment>& segments) noexcept
      : m_segments_(&segments)
  {
  }

  [[nodiscard]] double value(double volume, double /*flow*/) const override
  {
    return evaluate_production_factor(*m_segments_, volume);
  }
  [[nodiscard]] double volume_slope(double volume,
                                    double /*flow*/) const override
  {
    return production_factor_slope(*m_segments_, volume);
  }
  [[nodiscard]] double max_value(double lo, double hi) const override
  {
    return max_production_factor(*m_segments_, lo, hi);
  }
  [[nodiscard]] double max_breakpoint() const override
  {
    auto hi = std::numeric_limits<double>::lowest();
    for (const auto& seg : *m_segments_) {
      hi = std::max(hi, seg.volume);
    }
    return hi;
  }
  [[nodiscard]] bool has_volume_slope() const override
  {
    return std::ranges::any_of(*m_segments_,
                               [](const ProductionFactorSegment& seg)
                               { return seg.slope != 0.0; });
  }

private:
  const std::vector<ProductionFactorSegment>* m_segments_;
};

/// Which unit the coefficient belongs to.
enum class HeadSide : uint8_t
{
  turbine = 0,  ///< conversion row `gen − k·pf·q = 0`, coefficient `−k·pf`
  pump = 1,  ///< conversion row `k·pf·q − load = 0`, coefficient `+k·pf`
};

/// Per-block conversion row and flow column of a head-dependent unit.
struct HeadCoeffIndex
{
  RowIndex row;  ///< Conversion-rate constraint row
  ColIndex col;  ///< Water flow column
  /// Multiplier `k` of `pf` [p.u.]: the turbine efficiency, or
  /// 1 / efficiency for a pump.
  Real efficiency {};
  /// Guard row `gen ≤ eff·pf_cap·q` (taylor mode only).
  std::optional<RowIndex> cap_row {};
  /// Operating-point flow `q0` [m³/s] of the last optimal solve (taylor,
  /// and iterative on a flow-dependent curve).
  Real flow0 {0.0};
  /// Generation column of the conversion row (turbine side; unset when
  /// the row has no power term) and the block duration [h]: the
  /// end-of-run check `factor_gap`.
  std::optional<ColIndex> power_col {};
  Real duration {0.0};
  /// The row is `gen = …` (false: `gen ≤ …`, water may be wasted).
  bool equality {false};
};

/// Label of the rows a `HeadFactorLink` adds.
struct HeadLinkLabel
{
  std::string_view class_name {};  ///< full class name of the owner
  Uid uid {unknown_uid};  ///< uid of the owner
};

/**
 * @brief The LP side of a volume-dependent hydro conversion coefficient
 *        (see the file comment).
 */
class HeadFactorLink
{
public:
  using BCoeffMap = flat_map<BlockUid, HeadCoeffIndex>;

  /// Name of the taylor-mode guard row `gen ≤ eff·pf_cap·q`.
  static constexpr std::string_view HeadCapName {"head_cap"};

  explicit HeadFactorLink(HeadSide side = HeadSide::turbine) noexcept
      : m_side_(side)
  {
  }

  /// The conversion rows and flow columns of @p turbine in a cell (the
  /// flow column from the source TurbineLP wrote the row with: a FlowLP,
  /// the built-in arc or a coupling Waterway); nullopt when the turbine
  /// has no conversion row in the cell (inactive).
  [[nodiscard]] static std::optional<BCoeffMap> turbine_cells(
      const SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      const TurbineLP& turbine);

  /// The conversion rows and waterway flow columns of @p pump in a cell
  /// (`k` = 1 / efficiency); nullopt when the pump has none there.
  [[nodiscard]] static std::optional<BCoeffMap> pump_cells(
      const SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      const PumpLP& pump);

  /// `model_options.lossless`, turbine paired with a pump: `taylor` runs
  /// as `iterative` on one signed flow, and any mode as `fixed` on two
  /// columns (the pump converts at the build-time rate of the turbine).
  [[nodiscard]] static ProductionFactorMode lossless_mode(
      const SystemContext& sc, Uid turbine_uid, ProductionFactorMode mode);

  /// True under `model_options.lossless` when a pump is the twin of the
  /// turbine @p turbine_uid (the pair shares the turbine's build-time
  /// rate, so a build-time rewrite of the coefficient would split it).
  [[nodiscard]] static bool has_lossless_twin(const SystemContext& sc,
                                              Uid turbine_uid);

  /**
   * @brief Register the cells of one (scenario, stage)
   *
   * Caches the reservoir refs (only when the reservoir has an `eini`:
   * a missing cache is the `update_lp` no-op signal), stores @p mode and,
   * in `taylor` mode on a curve with a volume slope, turns every
   * conversion row into `≤` and adds the guard row
   * `gen ≤ eff·pf_cap·q` (`pf_cap` = the curve's largest value on the
   * `efin` bounds, or the build-time rate when larger).
   *
   * @return The reservoir cache of the cell (nullopt: no `eini`, or the
   *         reservoir is inactive in the cell).
   */
  std::optional<ReservoirRefCache> add_cell(const SystemContext& sc,
                                            const ScenarioLP& scenario,
                                            const StageLP& stage,
                                            LinearProblem& lp,
                                            BCoeffMap bmap,
                                            const ReservoirLP& reservoir,
                                            ProductionFactorMode mode,
                                            const HeadFactorCurve& curve,
                                            HeadLinkLabel label);

  /// `update_lp` hook: no-op under `fixed` or without a reservoir cache;
  /// else the iterative coefficient or the taylor plane at the volume
  /// `(vini + vfin)/2` of the last solve.  Returns the number of blocks
  /// (coefficients) updated.
  [[nodiscard]] int update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              const HeadFactorCurve& curve);

  /// Write `∓k·pf(volume[, q0])` on every block of the (scenario, stage).
  /// @return Number of coefficients updated.
  int update_conversion_coeff(LinearInterface& li,
                              ScenarioUid suid,
                              StageUid tuid,
                              Real volume,
                              const HeadFactorCurve& curve);

  /// Write the Taylor plane at `(volume, q0)` (see the file comment);
  /// `q0` is the flow of the last optimal solve of @p li (the previous
  /// one when no solution is available; 0 at build, so the plane starts
  /// as `pf(V0)·q`).  @return Number of blocks updated.
  int update_taylor_plane(LinearInterface& li,
                          ScenarioUid suid,
                          StageUid tuid,
                          Real volume,
                          const ReservoirRefCache& rc,
                          const HeadFactorCurve& curve);

  [[nodiscard]] auto coeff_indices_at(ScenarioUid suid, StageUid tuid) const
      -> const BCoeffMap&
  {
    return m_coeff_indices_.at({suid, tuid});
  }

  [[nodiscard]] auto has_coeff_indices(ScenarioUid suid, StageUid tuid) const
      -> bool
  {
    return m_coeff_indices_.contains({suid, tuid});
  }

  /// The reservoir cache of a cell, or nullptr.
  [[nodiscard]] const ReservoirRefCache* find_reservoir_cache(
      ScenarioUid suid, StageUid tuid) const
  {
    const auto it = m_reservoir_caches_.find({suid, tuid});
    return it != m_reservoir_caches_.end() ? &it->second : nullptr;
  }

  /// Difference between the solved generation and `eff·pf(V, q)·q` at
  /// the solved volume and flow, over every registered cell (see
  /// `hydro_factor_gap.hpp`).  nullopt when nothing is checked: a pump,
  /// `fixed` mode, or no cell with a reservoir volume.
  /// @p primal maps a ColIndex to its physical solution value.
  template<typename Primal>
  [[nodiscard]] std::optional<HydroFactorGap> factor_gap(
      const HeadFactorCurve& curve, const Primal& primal) const
  {
    if (m_side_ == HeadSide::pump || m_mode_ == ProductionFactorMode::fixed) {
      return std::nullopt;
    }
    std::optional<HydroFactorGap> gap;
    for (const auto& [st_key, bmap] : m_coeff_indices_) {
      const auto* rc =
          find_reservoir_cache(std::get<0>(st_key), std::get<1>(st_key));
      if (rc == nullptr) {
        continue;
      }
      // `stage_start`: the factor belongs to the start volume, by choice.
      const double vini = primal(rc->eini_col);
      const double volume = m_mode_ == ProductionFactorMode::stage_start
          ? vini
          : 0.5 * (vini + primal(rc->efin_col));
      for (const auto& [buid, ci] : bmap) {
        if (!ci.power_col) {
          continue;
        }
        const double flow = std::max(0.0, primal(ci.col));
        if (!gap) {
          gap.emplace();
        }
        gap->add(primal(*ci.power_col),
                 ci.efficiency * curve.value(volume, flow) * flow,
                 ci.duration,
                 ci.equality);
      }
    }
    return gap;
  }

  /// Every registered cell (outputs).
  [[nodiscard]] const auto& cells() const noexcept { return m_coeff_indices_; }

  [[nodiscard]] ProductionFactorMode mode() const noexcept { return m_mode_; }
  [[nodiscard]] HeadSide side() const noexcept { return m_side_; }

private:
  /// The flow-column refresh of `q0` from the last optimal solve.
  static void refresh_flow0(const LinearInterface& li, BCoeffMap& bmap);

  IndexHolder2<ScenarioUid, StageUid, BCoeffMap> m_coeff_indices_;
  IndexHolder2<ScenarioUid, StageUid, ReservoirRefCache> m_reservoir_caches_;
  ProductionFactorMode m_mode_ {ProductionFactorMode::iterative};
  HeadSide m_side_ {HeadSide::turbine};
};

}  // namespace gtopt
