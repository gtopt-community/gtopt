/**
 * @file      reliability_zone.hpp
 * @brief     ReliabilityZone: valuation of the distribution reliability
 *            indices (EENS, SAIDI, SAIFI)
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * With `model_options.reliability_mode = "radial_flow"` the reliability
 * rows (`reliability_radial.hpp`) compute, per (scenario, stage), the
 * expected energy not supplied (EENS) [MWh/yr], SAIDI [h/(cust·yr)] and
 * SAIFI [int./(cust·yr)] of the radial network.  The zone owns these
 * index columns and prices them as yearly costs:
 *
 *   C_rel = eens_cost · EENS + Inc_SAIDI + Inc_SAIFI      [$/yr]
 *
 * Per index the incentive scheme is chosen by the fields set:
 *
 * - linear (Jooshaki et al., IEEE TPWRS 2019 / 2022):
 *   `Inc = incentive_rate · (index − benchmark)`, negative = reward;
 * - five-zone (Jooshaki et al., IEEE Access 2020, eqs. (30)-(41)):
 *   reward cap below `reward_cap_point`, reward slope `reward_rate`
 *   up to `reward_point`, dead zone up to `penalty_point`, penalty
 *   slope `penalty_rate` up to `penalty_cap_point`, penalty cap above.
 *
 * Design: an internal design note.
 */

#pragma once

#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct ReliabilityZone
 * @brief Regulated area whose reliability indices enter the objective
 *
 * Phase 1 supports one zone covering every LinDistFlow bus.  All
 * monetary fields are yearly [$/yr per unit]; the LP charges them for
 * the stage duration (`× stage hours / 8760`), discounted like any
 * stage cost.
 */
struct ReliabilityZone
{
  static constexpr LPClassName class_name {"ReliabilityZone"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status

  /// Revenue lost per MWh not supplied [$/MWh].  Unset → EENS reported,
  /// not priced.
  OptTRealFieldSched eens_cost {};

  /// @name SAIDI incentive [h/(cust·yr)]
  /// @{
  OptTRealFieldSched saidi_benchmark {};  ///< Linear scheme benchmark
  /// Linear scheme rate [$/yr per h/(cust·yr)]
  OptTRealFieldSched saidi_incentive_rate {};
  OptTRealFieldSched saidi_reward_rate {};  ///< Five-zone reward slope
  OptTRealFieldSched saidi_penalty_rate {};  ///< Five-zone penalty slope
  OptTRealFieldSched saidi_reward_cap_point {};  ///< RCP
  OptTRealFieldSched saidi_reward_point {};  ///< RP
  OptTRealFieldSched saidi_penalty_point {};  ///< PP
  OptTRealFieldSched saidi_penalty_cap_point {};  ///< PCP
  /// @}

  /// @name SAIFI incentive [int./(cust·yr)]
  /// @{
  OptTRealFieldSched saifi_benchmark {};
  OptTRealFieldSched saifi_incentive_rate {};
  OptTRealFieldSched saifi_reward_rate {};
  OptTRealFieldSched saifi_penalty_rate {};
  OptTRealFieldSched saifi_reward_cap_point {};
  OptTRealFieldSched saifi_reward_point {};
  OptTRealFieldSched saifi_penalty_point {};
  OptTRealFieldSched saifi_penalty_cap_point {};
  /// @}
};

}  // namespace gtopt
