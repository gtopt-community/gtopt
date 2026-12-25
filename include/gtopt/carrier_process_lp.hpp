/**
 * @file      carrier_process_lp.hpp
 * @brief     LP wrapper for ``CarrierProcess``
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per (scenario, stage, block) and mode m: one ``activity`` column with
 * cost ``vcost · dur``.  Each input flow stamps ``−ratio`` and each
 * output flow ``+ratio`` on the activity of its mode in the balance row
 * of its node (resolved through ``visit_carrier_node``).  With a finite
 * or expandable capacity, one ``capacity`` row per block (one mode on a
 * fixed capacity: a column bound instead, no row):
 *
 *     cf · cta · capainst − Σ_m activity_m ≥ 0      (expandable)
 *     − Σ_m activity_m ≥ − cf · cta · capacity      (fixed)
 *
 * written as ``≥`` like the Generator / CarrierConverter capacity rows,
 * so the ``capacity`` dual is ≥ 0 for every class: the value of one more
 * unit of activity rate in the block (it carries the block duration,
 * probability and discount, as a bus dual does).
 * The capacity columns come from ``CapacityObjectLP``; ``capmin``
 * raises the lower bound of ``capainst`` and ``annual_fixed_cost`` is
 * priced on it (an objective constant for a fixed capacity).
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/carrier_arc.hpp>
#include <gtopt/carrier_process.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

using CarrierProcessLPId = ObjectId<class CarrierProcessLP>;
using CarrierProcessLPSId = ObjectSingleId<class CarrierProcessLP>;

class CarrierProcessLP : public CapacityObjectLP<CarrierProcess>
{
public:
  /// Activity column of mode 1 (and the PAMPL attribute of mode 1).
  static constexpr std::string_view ActivityName {"activity"};
  /// Activity columns of the named modes 1..8 (mode 1 is ``activity``);
  /// `mode_activity_name` names every mode.
  static constexpr std::array<std::string_view, CarrierProcess::max_named_modes>
      ModeActivityNames {
          "activity",
          "activity_2",
          "activity_3",
          "activity_4",
          "activity_5",
          "activity_6",
          "activity_7",
          "activity_8",
      };
  /// Per-block capacity row ``cf · cta · capacity − Σ_m activity_m ≥ 0``.
  static constexpr std::string_view CapacityName {"capacity"};
  static constexpr std::string_view TypeKey {"type"};

  using CapacityBase = CapacityObjectLP<CarrierProcess>;

  [[nodiscard]] constexpr auto&& carrier_process(this auto&& self) noexcept
  {
    return self.object();
  }

  explicit CarrierProcessLP(const CarrierProcess& pprocess,
                            const InputContext& ic);

  /// Active in @p stage AND every part the element needs to build is
  /// active (its bus / junction / node ends).  `add_to_lp` builds
  /// nothing when this is false, and the UserConstraint resolver's
  /// activity probe reads it, so a term on such an element is an
  /// implicit 0 (active audit; ).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  bool add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  bool add_to_output(OutputContext& out) const;

  /// Number of modes of operation (≥ 1).
  [[nodiscard]] constexpr std::size_t num_modes() const noexcept
  {
    return m_modes_;
  }

  /// Name of the activity column of mode slot @p slot (0-based):
  /// `activity`, `activity_2`, … (stable storage, any slot below
  /// `CarrierProcess::max_modes`).
  [[nodiscard]] static std::string_view mode_activity_name(std::size_t slot);

  /// Activity columns of @p mode (1-based) in a cell; empty when the
  /// process (or one of its nodes) is out of service there, or when
  /// the process has fewer modes.  Throws `std::out_of_range` for a
  /// mode outside [1, max(num_modes, max_named_modes)].
  [[nodiscard]] const BIndexHolder<ColIndex>& activity_cols_at(
      const ScenarioLP& scenario, const StageLP& stage, int mode = 1) const
  {
    const auto slot = checked_integral<std::size_t>(mode - 1);
    const auto limit = std::max(
        m_modes_, static_cast<std::size_t>(CarrierProcess::max_named_modes));
    if (!slot || *slot >= limit) {
      throw std::out_of_range {std::format(
          "CarrierProcessLP: mode {} out of range [1, {}]", mode, limit)};
    }
    if (*slot >= m_activity_cols_.size()) {
      return empty_activity_cols();
    }
    return find_or_empty_inner(m_activity_cols_[*slot], scenario, stage);
  }

  /// Capacity rows of a cell (``≥``, dual ≥ 0); empty when the process
  /// has none there (fixed one-mode capacity, unbounded, inactive).
  [[nodiscard]] const auto& capacity_rows_at(const ScenarioLP& scenario,
                                             const StageLP& stage) const
  {
    return find_or_empty_inner(m_capacity_rows_, scenario, stage);
  }

  /// @name Parameter accessors for PAMPL user-constraint resolution
  /// @{
  [[nodiscard]] auto param_vcost(StageUid s, BlockUid b) const
  {
    return m_vcost_.at(s, b);
  }
  [[nodiscard]] auto param_capacity_factor(StageUid s, BlockUid b) const
  {
    return m_capacity_factor_.at(s, b);
  }
  [[nodiscard]] OptReal param_capacity_to_activity() const
  {
    return carrier_process().capacity_to_activity.value_or(1.0);
  }
  [[nodiscard]] auto param_annual_fixed_cost(StageUid s) const
  {
    return m_annual_fixed_cost_.at(s);
  }
  [[nodiscard]] auto param_capmin(StageUid s) const { return m_capmin_.at(s); }
  /// @}

  /// Lossless mode: the arc of a one-input, one-output conversion (unset
  /// otherwise) and its columns in a cell, read by `CarrierLoop`.
  [[nodiscard]] const std::optional<CarrierArc>& loop_arc() const noexcept
  {
    return m_loop_arc_;
  }
  [[nodiscard]] const BIndexHolder<CarrierLoopColumn>* find_loop_columns(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = m_loop_columns_.find({scenario.uid(), stage.uid()});
    return it != m_loop_columns_.end() ? &it->second : nullptr;
  }

private:
  OptTBRealSched m_vcost_;
  OptTBRealSched m_capacity_factor_;
  OptTRealSched m_annual_fixed_cost_;
  OptTRealSched m_capmin_;
  std::size_t m_modes_ {1};

  /// The shared empty holder of `activity_cols_at` for an unused mode.
  [[nodiscard]] static const BIndexHolder<ColIndex>& empty_activity_cols();

  std::vector<STBIndexHolder<ColIndex>> m_activity_cols_ {};
  STBIndexHolder<RowIndex> m_capacity_rows_;

  bool m_lossless_ {false};  ///< `model_options.lossless`
  std::optional<CarrierArc> m_loop_arc_ {};
  STBIndexHolder<CarrierLoopColumn> m_loop_columns_ {};
  STBIndexHolder<CarrierLoopFold> m_loop_folds_ {};
};

static_assert(CarrierProcessLP::Element::class_name
                  == LPClassName {"CarrierProcess"},
              "CarrierProcess::class_name must remain \"CarrierProcess\"");

}  // namespace gtopt
