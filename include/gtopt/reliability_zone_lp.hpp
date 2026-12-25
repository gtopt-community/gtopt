/**
 * @file      reliability_zone_lp.hpp
 * @brief     LP wrapper of ReliabilityZone: index columns and incentives
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per active (scenario, stage), with `model_options.reliability_mode`
 * on, `add_to_lp` creates the index columns
 *
 *   eens  ≥ 0  [MWh/yr],   saidi ≥ 0  [h/(cust·yr)],
 *   saifi ≥ 0  [int./(cust·yr)]
 *
 * and their valuation (yearly costs charged for the stage hours,
 * `× duration / 8760 × probability × discount`):
 *
 *   - `eens_cost` on `eens`;
 *   - linear incentive: `incentive_rate` on the index column plus the
 *     constant `−incentive_rate · benchmark` (objective constant);
 *   - five-zone incentive (Jooshaki et al., IEEE Access 2020,
 *     eqs. (30)-(41)): five segment columns σ₁…σ₅, the dead-zone and
 *     penalty-cap binaries ω_DZ, ω_PC and the incentive column
 *     `incentive_<index> ≥ −RCap + IRR·σ₂ + IPR·σ₄`.
 *
 * The rows that DEFINE the index columns (`eens = Σ_l ENS_l`, …) are
 * written later in the same (scenario, stage) by the reliability pass
 * (`reliability_radial.hpp`), after the radiality rows exist; the
 * columns are created here so that user constraints can read
 * `reliability_zone("z").saidi`.
 */

#pragma once

#include <map>
#include <optional>
#include <string_view>

#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/reliability_zone.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

class ReliabilityZoneLP : public ObjectLP<ReliabilityZone>
{
public:
  using Base = ObjectLP<ReliabilityZone>;

  /// Index columns / their defining rows (output and PAMPL names).
  static constexpr std::string_view EensName {"eens"};
  static constexpr std::string_view SaidiName {"saidi"};
  static constexpr std::string_view SaifiName {"saifi"};
  /// Incentive cost columns of the five-zone scheme [$/yr].
  static constexpr std::string_view IncentiveSaidiName {"incentive_saidi"};
  static constexpr std::string_view IncentiveSaifiName {"incentive_saifi"};
  /// Per-line contributions, written under the `Line` class.
  static constexpr std::string_view LineEnsName {"rel_ens"};
  static constexpr std::string_view LineCidName {"rel_cid"};
  static constexpr std::string_view LineCiName {"rel_ci"};

  explicit ReliabilityZoneLP(const ReliabilityZone& zone,
                             const InputContext& ic);

  [[nodiscard]] constexpr auto&& reliability_zone(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Index columns of one (scenario, stage); nullopt when the zone is
  /// inactive there or the reliability mode is off.
  struct IndexCols
  {
    ColIndex eens {};
    ColIndex saidi {};
    ColIndex saifi {};
  };
  [[nodiscard]] std::optional<IndexCols> index_cols(const ScenarioLP& scenario,
                                                    const StageLP& stage) const;

  /// Incentive column of the five-zone scheme of SAIDI (@p saidi true)
  /// or SAIFI; nullopt when that index has no five-zone scheme there.
  [[nodiscard]] std::optional<ColIndex> incentive_col(
      const ScenarioLP& scenario, const StageLP& stage, bool saidi) const;

  /// Called by the reliability pass with the rows that define the index
  /// columns (their duals are written as `<index>_dual`).
  void set_index_rows(const ScenarioLP& scenario,
                      const StageLP& stage,
                      RowIndex eens,
                      RowIndex saidi,
                      RowIndex saifi);

  /// Called by the reliability pass with the contribution columns of one
  /// line (`ENS_l`, `CID_l`, `CI_l`), written as `Line/rel_*`.
  void set_line_cols(const Id& line_id,
                     const ScenarioLP& scenario,
                     const StageLP& stage,
                     ColIndex ens,
                     ColIndex cid,
                     ColIndex ci);

private:
  /// Yearly incentive schedules of one index.
  struct Scheme
  {
    Scheme(const InputContext& ic,
           const Id& id,
           OptTRealFieldSched pbenchmark,
           OptTRealFieldSched pincentive_rate,
           OptTRealFieldSched preward_rate,
           OptTRealFieldSched ppenalty_rate,
           OptTRealFieldSched preward_cap_point,
           OptTRealFieldSched preward_point,
           OptTRealFieldSched ppenalty_point,
           OptTRealFieldSched ppenalty_cap_point);

    OptTRealSched benchmark;
    OptTRealSched incentive_rate;
    OptTRealSched reward_rate;
    OptTRealSched penalty_rate;
    OptTRealSched reward_cap_point;
    OptTRealSched reward_point;
    OptTRealSched penalty_point;
    OptTRealSched penalty_cap_point;
  };

  /// Writes the incentive of one index on @p index_col; @p index_ub
  /// bounds the index (big-M of the penalty-cap segment).
  void add_scheme(const SystemContext& sc,
                  const ScenarioLP& scenario,
                  const StageLP& stage,
                  LinearProblem& lp,
                  const Scheme& scheme,
                  std::string_view index_name,
                  std::string_view incentive_name,
                  ColIndex index_col,
                  double index_ub,
                  STIndexHolder<ColIndex>& incentive_cols);

  OptTRealSched eens_cost_;
  Scheme saidi_;
  Scheme saifi_;

  STIndexHolder<ColIndex> eens_cols_;
  STIndexHolder<ColIndex> saidi_cols_;
  STIndexHolder<ColIndex> saifi_cols_;
  STIndexHolder<ColIndex> incentive_saidi_cols_;
  STIndexHolder<ColIndex> incentive_saifi_cols_;
  STIndexHolder<RowIndex> eens_rows_;
  STIndexHolder<RowIndex> saidi_rows_;
  STIndexHolder<RowIndex> saifi_rows_;

  struct LineCols
  {
    Id id;
    STIndexHolder<ColIndex> ens;
    STIndexHolder<ColIndex> cid;
    STIndexHolder<ColIndex> ci;
  };
  std::map<Uid, LineCols> line_cols_;
};

using ReliabilityZoneLPSId = ObjectSingleId<ReliabilityZoneLP>;

static_assert(ReliabilityZoneLP::Element::class_name
                  == LPClassName {"ReliabilityZone"},
              "ReliabilityZone::class_name must remain \"ReliabilityZone\"");

}  // namespace gtopt
