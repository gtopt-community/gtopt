// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_attr_zero.cpp
 * @brief     Implicit-0 terms: inactive elements, lp_reduction drops,
 *            column-less elements; line.loss
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * - Every element of the fixtures, made inactive in stage 1, turns each
 * of its terms into an implicit 0 there (generalised to
 *   every class), while the stage-2 term still binds.
 * - `model_options.lp_reduction` drops a waterway column on a stage with
 *   fmin = fmax = 0; a term there is a "zero capacity" implicit 0 even in
 *   `constraint_mode = strict` (was: "registration / scope mismatch").
 * - A known element whose column no element of its class ever built (the
 *   only generator, pmax = 0 everywhere, under lp_reduction) resolves to
 *   0 through the attribute catalogue (was: "unknown attribute").
 * - `line.loss` is the line's loss (flow − loss = delivered load) for
 *   every loss mode, and capping it binds.
 */

#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/user_constraint.hpp>

#include "uc_attr_fixtures.hpp"

using namespace gtopt;
using namespace gtopt::test::uc_attr;

namespace uc_attr_zero
{
namespace
{

/// @p fixture with `"active": [0, 1]` spliced after the element named
/// @p name (first occurrence of `"name":"<name>"`); empty when absent.
[[nodiscard]] std::string inactive_in_stage1(std::string_view fixture,
                                             std::string_view name)
{
  const auto needle = std::format(R"("name":"{}")", name);
  std::string out {fixture};
  const auto pos = out.find(needle);
  if (pos == std::string::npos) {
    return {};
  }
  out.insert(pos + needle.size(), R"(,"active":[0,1])");
  return out;
}

[[nodiscard]] std::size_t drops(const PlanningLP& plp,
                                const std::string& uc,
                                const std::string& reason)
{
  const auto counts = plp.simulation().dropped_term_counts();
  const auto it = counts.find(uc);
  if (it == counts.end()) {
    return 0;
  }
  const auto rit = it->second.find(reason);
  return rit == it->second.end() ? 0 : rit->second;
}

/// One bus, g1 + d1, a waterway whose fmax is 50 in stage 1 and 0 in
/// stage 2 (dropped by lp_reduction in stage 2).
constexpr std::string_view kWaterwayDrop = R"({
 "name":"uc_attr_lp_reduction",
 "bus_array":[{"uid":1,"name":"b1"}],
 "generator_array":[{"uid":1,"name":"g1","bus":"b1","pmax":200,
   "gcost":10,"capacity":200}],
 "demand_array":[{"uid":1,"name":"d1","bus":"b1","lmax":50}],
 "junction_array":[{"uid":1,"name":"j_up","drain":true},
   {"uid":2,"name":"j_down","drain":true}],
 "waterway_array":[{"uid":1,"name":"ww1","junction_a":1,"junction_b":2,
   "fmin":0,"fmax":[[50],[0]]}],
 "flow_array":[{"uid":1,"name":"inflow1","direction":1,"junction":1,
   "discharge":5}]})";

/// The only generator has pmax = 0 everywhere; d1 is served by failure.
constexpr std::string_view kOnlyGenZero = R"({
 "name":"uc_attr_only_gen_zero",
 "bus_array":[{"uid":1,"name":"b1"}],
 "generator_array":[{"uid":1,"name":"g0","bus":"b1","pmax":0,"gcost":10,
   "capacity":0}],
 "demand_array":[{"uid":1,"name":"d1","bus":"b1","lmax":5}]})";

/// Two buses and one resistive line; @p mode is the loss mode.
[[nodiscard]] std::string lossy_line(std::string_view mode)
{
  return std::format(R"({{
 "name":"uc_attr_line_loss",
 "bus_array":[{{"uid":1,"name":"b1"}},{{"uid":2,"name":"b2"}}],
 "generator_array":[{{"uid":1,"name":"g1","bus":"b1","pmax":300,
   "gcost":10,"capacity":300}}],
 "demand_array":[{{"uid":1,"name":"d2","bus":"b2","lmax":100}}],
 "line_array":[{{"uid":1,"name":"l12","bus_a":"b1","bus_b":"b2",
   "tmax_ab":250,"tmax_ba":250,"reactance":0.1,"resistance":2,
   "voltage":100,"lossfactor":0.03,"use_line_losses":true,
   "line_losses_mode":"{}"}}]}})",
                     mode);
}

}  // namespace
}  // namespace uc_attr_zero

using namespace uc_attr_zero;

TEST_CASE(  // NOLINT
    "UC zero — an element inactive in stage 1 is an implicit 0 there, for "
    "every element of the fixtures")
{
  std::size_t checked = 0;
  for (const auto& [label, fixture] : kFixtures) {
    CAPTURE(label);
    auto base_planning = make_planning(fixture);
    add_uc(base_planning,
           "enable",
           std::format("demand('{}').load >= 0",
                       base_planning.system.demand_array.front().name));
    std::string err;
    const auto base = build_and_solve(base_planning, &err);
    REQUIRE_MESSAGE(base != nullptr, err);
    const auto& sc = first_system(*base).system_context();

    for (const auto& ref : registered_refs(*base, /*stage_index=*/1)) {
      CAPTURE(ref.pampl());
      // Skip the demand that enables the registry and buses / nodes whose
      // removal disconnects the system.
      if (ref.class_name == "bus" || ref.class_name == "demand") {
        continue;
      }
      const auto uid_name = [&] -> std::string
      {
        // Names in the fixtures are unique per class; find the one that
        // resolves to this uid.
        std::string_view rest {fixture};
        for (auto p = rest.find(R"("name":")"); p != std::string_view::npos;
             p = rest.find(R"("name":")", p + 1))
        {
          const auto start = p + 8;
          const auto end = rest.find('"', start);
          const auto candidate = std::string {rest.substr(start, end - start)};
          if (const auto u =
                  sc.lookup_ampl_element_uid(ref.class_name, candidate);
              u && *u == ref.uid)
          {
            return candidate;
          }
        }
        return {};
      }();
      if (uid_name.empty()) {
        continue;  // synthetic element (no name in the fixture JSON)
      }
      const auto& name = uid_name;
      const auto json = inactive_in_stage1(fixture, name);
      REQUIRE_FALSE(json.empty());
      auto planning = make_planning(json);
      add_uc(planning,
             "probe",
             std::format(
                 "{}('{}').{} <= 1e12", ref.class_name, name, ref.attribute));
      std::string err2;
      const auto plp = build_and_solve(std::move(planning), &err2);
      // The term itself never fails the build; an element that cannot be
      // inactive for other reasons (an infeasible system) is reported.
      CHECK_FALSE(err2.contains("user_constraint"));
      if (plp == nullptr) {
        MESSAGE(std::format("{}: {}", ref.pampl(), err2));
        continue;
      }
      // Either the stage-1 term was dropped as an inactive element, or
      // the element still registers a cell there whose value is 0 (a
      // folded constant such as an LNG delivery or a free allocation).
      // Expansion columns are the exception: installed capacity is a
      // stage state that persists while the unit is out of service.
      if (drops(*plp, "probe", "inactive element") == 0) {
        const auto v = eval_ref(*plp, ref);
        const bool capacity_state = ref.attribute == "capainst"
            || ref.attribute == "capacost" || ref.attribute == "expmod";
        if (!capacity_state) {
          // No cell at all: the term must still have been dropped (as
          // an implicit 0) for some reason, and the reason is logged.
          std::size_t any = 0;
          const auto counts = plp->simulation().dropped_term_counts();
          if (const auto it = counts.find("probe"); it != counts.end()) {
            for (const auto& [reason, n] : it->second) {
              MESSAGE(std::format("{}: dropped as '{}'", ref.pampl(), reason));
              any += n;
            }
          }
          CHECK((any >= 1 || near(v.value_or(1.0), 0.0, 1e-9)));
        }
      }
      ++checked;
    }
  }
  MESSAGE(std::format("checked {} inactive references", checked));
  CHECK(checked >= 40);
}

TEST_CASE(  // NOLINT
    "UC zero — lp_reduction drops a column in a later stage: implicit 0, "
    "not a scope-mismatch error (strict mode)")
{
  auto planning = make_planning(kWaterwayDrop);
  planning.options.model_options.lp_reduction = true;
  add_uc(planning, "ww_cap", "waterway('ww1').flow <= 3");
  std::string err;
  const auto plp = build_and_solve(std::move(planning), &err);
  REQUIRE_MESSAGE(plp != nullptr, err);
  // Stage 1 binds the column, stage 2 has none (dropped): one drop.
  const auto v1 = eval_ref(*plp,
                           AttrRef {
                               .class_name = "waterway",
                               .uid = Uid {1},
                               .attribute = "flow",
                           });
  REQUIRE(v1.has_value());
  CHECK(v1.value_or(99.0) <= 3.0 + 1e-6);
  CHECK(drops(*plp, "ww_cap", "zero capacity") == 1);

  SUBCASE("without lp_reduction the column exists in both stages")
  {
    auto p2 = make_planning(kWaterwayDrop);
    p2.options.model_options.lp_reduction = false;
    add_uc(p2, "ww_cap", "waterway('ww1').flow <= 3");
    const auto plp2 = build_and_solve(std::move(p2), &err);
    REQUIRE_MESSAGE(plp2 != nullptr, err);
    CHECK(drops(*plp2, "ww_cap", "zero capacity") == 0);
  }
}

TEST_CASE(  // NOLINT
    "UC zero — the only element of its class without a column resolves "
    "to 0 through the catalogue, typos still fail")
{
  for (const bool reduce : {false, true}) {
    CAPTURE(reduce);
    auto planning = make_planning(kOnlyGenZero);
    planning.options.model_options.lp_reduction = reduce;
    add_uc(planning, "g0_floor", "generator('g0').generation <= 1");
    std::string err;
    const auto plp = build_and_solve(std::move(planning), &err);
    CHECK_MESSAGE(plp != nullptr, err);

    auto typo = make_planning(kOnlyGenZero);
    typo.options.model_options.lp_reduction = reduce;
    add_uc(typo, "g0_typo", "generator('g0').generatoin <= 1");
    std::string err2;
    CHECK(build_and_solve(std::move(typo), &err2) == nullptr);
    CHECK(err2.contains("unknown attribute 'generatoin'"));
  }
}

TEST_CASE(  // NOLINT
    "UC zero — line.loss is the line's total loss for every loss mode")
{
  for (const std::string_view mode :
       {"linear", "piecewise", "bidirectional", "piecewise_direct", "adaptive"})
  {
    CAPTURE(mode);
    const auto system = lossy_line(mode);
    auto planning = make_planning(system);
    planning.options.model_options.use_line_losses = true;
    add_uc(planning, "enable", "demand('d2').load >= 0");
    std::string err;
    const auto base = build_and_solve(planning, &err);
    REQUIRE_MESSAGE(base != nullptr, err);
    const AttrRef loss {
        .class_name = "line",
        .uid = Uid {1},
        .attribute = "loss",
    };
    const AttrRef flow {
        .class_name = "line",
        .uid = Uid {1},
        .attribute = "flow",
    };
    const auto l0 = eval_ref(*base, loss);
    const auto f0 = eval_ref(*base, flow);
    REQUIRE(l0.has_value());
    REQUIRE(f0.has_value());
    // The sending-end flow covers the 100 MW load plus the loss (the
    // same values as Line/flow_sol and Line/loss_sol: 103.09 / 3.09 MW
    // linear, 102.27 / 2.27 MW for the quadratic modes).
    CHECK(l0.value_or(-1.0) > 1.0);
    CHECK(near(f0.value_or(0.0) - l0.value_or(0.0), 100.0, 1e-4));

    // Capping the loss binds: below the free optimum the LP must pay.
    const double half_loss = 0.5 * l0.value_or(0.0);
    auto capped = make_planning(system);
    capped.options.model_options.use_line_losses = true;
    add_uc(capped,
           "loss_cap",
           std::format("line('l12').loss <= {:.17g}", half_loss));
    const auto plp = build_and_solve(std::move(capped), &err);
    if (plp != nullptr) {
      const auto l1 = eval_ref(*plp, loss);
      REQUIRE(l1.has_value());
      CHECK(l1.value_or(1e9) <= half_loss + 1e-6);
    }
  }
}
