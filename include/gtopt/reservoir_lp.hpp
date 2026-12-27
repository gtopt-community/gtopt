/**
 * @file      reservoir_lp.hpp
 * @brief     Defines the ReservoirLP class for linear programming
 * representation
 * @date      Wed Jul 30 23:15:21 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the ReservoirLP class which provides the linear
 * programming representation of water reservoirs, including their storage
 * constraints and relationships with junctions and waterways.
 */

#pragma once

#include <limits>
#include <map>
#include <vector>

#include <gtopt/emin_ramp.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/storage_lp.hpp>
#include <gtopt/water_travel_route.hpp>

namespace gtopt
{
using ReservoirLPId = ObjectId<class ReservoirLP>;
using ReservoirLPSId = ObjectSingleId<class ReservoirLP>;

/**
 * @brief Linear programming representation of a water reservoir
 *
 * This class extends StorageLP to provide LP-specific functionality for
 * reservoirs, including:
 * - Storage capacity constraints
 * - Water extraction constraints
 * - Relationships with connected junctions
 */
class ReservoirLP : public StorageLP<ObjectLP<Reservoir>>
{
public:
  static constexpr std::string_view ExtractionName {"extraction"};
  /// User-constraint (PAMPL) alias of the storage `energy` column: for a
  /// reservoir the stored quantity is a water volume, so
  /// `reservoir("R").volume` resolves to the same per-block columns as
  /// `reservoir("R").energy` (docs/user-constraints.md).
  static constexpr std::string_view VolumeName {"volume"};

  /// Parquet stem for the per-block volume-balance dual.  Industry
  /// convention names this quantity "water value" (PLEXOS Water
  /// Storage `Shadow Price`, PSR-SDDP "valor del agua", PLP
  /// `cmgcse`, PyPSA `mu_energy_balance` — explicitly aliased as
  /// "water value" in PyPSA docs).  We publish under that name so
  /// the Parquet column is directly comparable with those reports.
  /// The Battery class keeps the generic `EnergyName` ("energy")
  /// since the equivalent term in storage literature is the more
  /// neutral "marginal storage value".  Only the dual stem is
  /// renamed; the underlying LP variable / row names — and thus
  /// `Reservoir.energy.sol` / `Reservoir.energy.cost` — are
  /// unchanged.
  static constexpr std::string_view WaterValueName {"water_value"};

  /// Row of the overflow-only spill hull (`spill_mode = "overflow"`):
  /// `drain_b · (crest_b − L_b) − Q · e_b ≤ −Q · L_b` per block.
  static constexpr std::string_view SpillOverflowName {"spill_overflow"};
  /// `spill_mode = "overflow_mip"`: binary "at the crest" indicator and
  /// its level row `e_b − (crest_b − L_b)·y_b ≥ L_b`.
  static constexpr std::string_view SpillOnName {"spill_on"};
  static constexpr std::string_view SpillCrestName {"spill_crest"};
  /// Overflow modes: valid inequality `drain_b ≤ Σ inflows of the
  /// reservoir junction in block b` (spill at the crest never exceeds the
  /// water arriving; see `add_overflow_inflow_cap`).
  static constexpr std::string_view SpillInflowName {"spill_inflow"};

  using StorageBase = StorageLP<ObjectLP<Reservoir>>;

  explicit ReservoirLP(const Reservoir& preservoir, const InputContext& ic);

  [[nodiscard]] constexpr auto&& reservoir(this auto&& self) noexcept
  {
    return self.object();
  }

  /// Overflow row of block @p buid (`spill_mode` overflow / overflow_mip);
  /// nullopt when the block has none.
  [[nodiscard]] std::optional<RowIndex> find_spill_overflow_row(
      const ScenarioLP& scenario, const StageLP& stage, BlockUid buid) const
  {
    const auto it = spill_overflow_rows.find({scenario.uid(), stage.uid()});
    if (it == spill_overflow_rows.end()) {
      return std::nullopt;
    }
    const auto bit = it->second.find(buid);
    return bit == it->second.end() ? std::nullopt
                                   : std::optional<RowIndex> {bit->second};
  }

  [[nodiscard]] constexpr auto junction_sid() const noexcept
  {
    return JunctionLPSId {reservoir().junction};
  }

  [[nodiscard]] constexpr auto flow_conversion_rate() const noexcept
  {
    // Unset (e.g. omitted in JSON) → the same hm³/(m³/s·h) default as the
    // C++ struct initialiser and the docs (was 3.6, the dam³ convention).
    return reservoir().flow_conversion_rate.value_or(
        Reservoir::default_flow_conversion_rate);
  }

  [[nodiscard]] constexpr auto spillway_cost() const noexcept
  {
    return reservoir().spillway_cost;
  }

  [[nodiscard]] constexpr auto spillway_capacity() const noexcept
  {
    return reservoir().spillway_capacity.value_or(+6'000.0);
  }

  /// Active in @p stage AND every part the element needs to build is
  /// active (its bus / junction / node ends).  `add_to_lp` builds
  /// nothing when this is false, and the UserConstraint resolver's
  /// activity probe reads it, so a term on such an element is an
  /// implicit 0 (active audit; ).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Resolved travel-time model of the spill (``none`` unless the
  /// reservoir has ``spill_junction`` and ``spill_travel_time > 0`` with
  /// ``use_water_travel_time`` on)
  /// on @p stage (``none`` on the non-periodic stages of SDDP /
  /// cascade; see resolve_water_travel_mode).
  [[nodiscard]] WaterTravelMode spill_travel_mode(const SystemContext& sc,
                                                  const StageLP& stage) const;

  /// True when the usable volume of @p stage (`emax` above the enforced
  /// floor in every block) can absorb the block-to-block change of the
  /// fixed inflows reaching the reservoir (`uniform_spill_volume`): its own
  /// and those of the junctions upstream up to the next reservoir, in every
  /// scenario.  All scenarios give one answer, so the LP rows are the same.
  [[nodiscard]] bool absorbs_uniform_spill(const SystemContext& sc,
                                           const StageLP& stage) const;

  /// True when the spill works of this reservoir (its drain, the drain of
  /// its junction, its spill waterways) carry one flow over @p stage: the
  /// rule of `spill_is_uniform`, and under `auto` only with the volume to
  /// absorb the inflow of each block (`absorbs_uniform_spill`): without it
  /// one spill flow would be infeasible.
  [[nodiscard]] bool spill_is_uniform_at(const SystemContext& sc,
                                         const StageLP& stage) const;

  /// Routing of the spill to `spill_junction` (empty unless a spill
  /// travel time is active).
  [[nodiscard]] const WaterTravelRoute& spill_route() const noexcept
  {
    return m_spill_route_;
  }

  /// Return the extraction column indices for (scenario, stage).
  ///
  /// Extraction columns represent the water extraction flow from the
  /// reservoir into its connected junction.
  [[nodiscard]] constexpr const auto& extraction_cols_at(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    return extraction_cols.at({scenario.uid(), stage.uid()});
  }

  /// Non-throwing lookup of the extraction columns of (scenario, stage);
  /// nullptr when the reservoir built none there.
  [[nodiscard]] const BIndexHolder<ColIndex>* find_extraction_cols(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = extraction_cols.find({scenario.uid(), stage.uid()});
    return it != extraction_cols.end() ? &it->second : nullptr;
  }

  /// Overflow modes only: after every element of (scenario, stage) has
  /// written its junction-balance terms, bound the drain by the inflow
  /// into the reservoir junction.  Called by the system build loop once
  /// the `add_to_lp` pass of the cell is complete.  No-op under
  /// `spill_mode = free`.
  void add_overflow_inflow_cap(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  /// @name Parameter accessors for user constraint resolution
  /// @{
  [[nodiscard]] auto param_capacity(StageUid s) const { return capacity.at(s); }
  /// @}

  /// emin ramp from eini (emin_ramp.hpp) of one stage: the floor cap of
  /// each block (stage block order, ramp level at the block end) and the
  /// stage-start cap.  +inf = no cap.
  struct EminRampStage
  {
    std::vector<double> caps {};
    double start {std::numeric_limits<double>::infinity()};
  };

  /// The ramp caps of @p stage, building the schedule on first use from
  /// the CASE `eini` over every simulation stage (never from a phase's
  /// trial state), so every scene / phase LP gets the same floor.
  /// nullptr when the reservoir has no active ramp in that stage.
  [[nodiscard]] const EminRampStage* emin_ramp_at(const SystemContext& sc,
                                                  const StageLP& stage);

  /// The whole ramp schedule (valid after the first `emin_ramp_at`).
  [[nodiscard]] constexpr const EminRampSchedule& emin_ramp_schedule()
      const noexcept
  {
    return m_emin_ramp_schedule_;
  }

private:
  void make_emin_ramp_schedule(const SystemContext& sc);

  bool m_emin_ramp_built_ {false};
  EminRampSchedule m_emin_ramp_schedule_ {};
  std::map<StageUid, EminRampStage> m_emin_ramp_ {};
  OptTRealSched capacity;
  STBIndexHolder<ColIndex> extraction_cols;
  /// Blocks with fmax = fmin = 0 and no extraction column (`lp_reduction`).
  ZeroCells zero_cells_;
  WaterTravelRoute m_spill_route_;
  /// Overflow-hull rows (`spill_mode = "overflow"` only).
  STBIndexHolder<RowIndex> spill_overflow_rows;
  /// Inflow-cap rows (overflow modes, `add_overflow_inflow_cap`).
  STBIndexHolder<RowIndex> spill_inflow_rows;

  /// Add the overflow-only spill rows of (scenario, stage): cap the
  /// storage at the crest and bound the drain by the convex hull of
  /// "no spill below the crest".
  /// Row of the block level on the last cycle of a periodic stage when it,
  /// and not the block column, carries the volume limits
  /// (`PeriodicBounds::last`); else none.
  [[nodiscard]] std::optional<RowIndex> last_cycle_level_row(
      const ScenarioLP& scenario,
      const StageLP& stage,
      const LinearProblem& lp,
      BlockUid buid,
      ColIndex ecol) const;

  void add_overflow_spill(const ScenarioLP& scenario,
                          const StageLP& stage,
                          LinearProblem& lp,
                          bool exact_mip);
};

// Pin the data-struct constant value so an accidental rename of the
// `Reservoir::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Reservoir"`).
static_assert(ReservoirLP::Element::class_name == LPClassName {"Reservoir"},
              "Reservoir::class_name must remain \"Reservoir\"");

}  // namespace gtopt
