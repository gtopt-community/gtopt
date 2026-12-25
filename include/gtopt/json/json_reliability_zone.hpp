/**
 * @file      json_reliability_zone.hpp
 * @brief     JSON serialization for ReliabilityZone
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/reliability_zone.hpp>

namespace daw::json
{
using gtopt::ReliabilityZone;

template<>
struct json_data_contract<ReliabilityZone>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_variant_null<"eens_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"saidi_benchmark",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saidi_incentive_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saidi_reward_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saidi_penalty_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saidi_reward_cap_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saidi_reward_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saidi_penalty_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saidi_penalty_cap_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_benchmark",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_incentive_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_reward_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_penalty_rate",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_reward_cap_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_reward_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_penalty_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"saifi_penalty_cap_point",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>>;

  constexpr static auto to_json_data(ReliabilityZone const& obj)
  {
    return std::forward_as_tuple(obj.uid,
                                 obj.name,
                                 obj.active,
                                 obj.eens_cost,
                                 obj.saidi_benchmark,
                                 obj.saidi_incentive_rate,
                                 obj.saidi_reward_rate,
                                 obj.saidi_penalty_rate,
                                 obj.saidi_reward_cap_point,
                                 obj.saidi_reward_point,
                                 obj.saidi_penalty_point,
                                 obj.saidi_penalty_cap_point,
                                 obj.saifi_benchmark,
                                 obj.saifi_incentive_rate,
                                 obj.saifi_reward_rate,
                                 obj.saifi_penalty_rate,
                                 obj.saifi_reward_cap_point,
                                 obj.saifi_reward_point,
                                 obj.saifi_penalty_point,
                                 obj.saifi_penalty_cap_point);
  }
};

}  // namespace daw::json
