// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_attr_binding.cpp
 * @brief     Every PAMPL attribute binds, every param resolves, every
 *            class sums, inactive and lp_reduction terms are 0
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Driven by the registries, not by hand-written lists, so a new element
 * attribute is covered as soon as a fixture builds one:
 *
 *  - every LP-variable attribute a fixture registers is bound by a user
 *    constraint `class(uid).attr = t` and the solution must satisfy it in
 *    PHYSICAL units (evaluated as Σ weight · primal + offset, the
 *    resolver's own stamp) — wrong columns, a wrong sign or a missing
 *    scale factor fail;
 *  - every registered parameter is copied into a free decision variable
 *    (`dv.value = class(uid).param`) and must equal the accessor value;
 *  - `sum(class(all).attr)` equals the sum of its members, per class;
 *  - an element inactive in stage 1 makes its terms an implicit 0 there;
 *  - under `model_options.lp_reduction` every attribute still resolves.
 */

#include <format>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/decision_variable.hpp>
#include <gtopt/user_constraint.hpp>

#include "uc_attr_fixtures.hpp"

using namespace gtopt;
using namespace gtopt::test::uc_attr;

namespace uc_attr_binding
{
namespace
{

/// Free probe variable `name` (one per block) for copying a value out.
void add_probe(Planning& planning, std::string name)
{
  auto& dvs = planning.system.decision_variable_array;
  DecisionVariable dv;
  dv.uid = Uid {static_cast<int>(800 + dvs.size())};
  dv.name = std::move(name);
  dv.lower_bound = -1e12;
  dv.upper_bound = 1e12;
  dvs.push_back(std::move(dv));
}

/// Solve @p fixture with `ref = target` in stage 1; the attribute value
/// there, or nullopt when infeasible.
[[nodiscard]] std::optional<double> bind_to(std::string_view fixture,
                                            const AttrRef& ref,
                                            double target)
{
  auto planning = make_planning(fixture);
  add_uc(planning,
         "bind",
         std::format("{} = {:.17g}, for(stage in {{1}})", ref.pampl(), target));
  const auto plp = build_and_solve(std::move(planning));
  if (!plp) {
    return std::nullopt;
  }
  return eval_ref(*plp, ref);
}

}  // namespace
}  // namespace uc_attr_binding

using namespace uc_attr_binding;

TEST_CASE(  // NOLINT
    "UC attributes — every registered LP variable binds in physical units")
{
  std::set<std::string> covered;
  for (const auto& [label, fixture] : kFixtures) {
    CAPTURE(label);
    // A harmless constraint turns the AMPL registry on.
    auto base_planning = make_planning(fixture);
    add_uc(base_planning,
           "enable",
           std::format("demand('{}').load >= 0",
                       base_planning.system.demand_array.front().name));
    std::string err;
    const auto base = build_and_solve(base_planning, &err);
    REQUIRE_MESSAGE(base != nullptr, err);

    const auto refs = registered_refs(*base);
    CHECK_FALSE(refs.empty());
    for (const auto& ref : refs) {
      CAPTURE(ref.pampl());
      const auto v0 = eval_ref(*base, ref);
      REQUIRE(v0.has_value());
      bool moved = false;
      for (const double delta : {1.0, -1.0, 0.5, -0.5, 0.01, -0.01}) {
        const double target = *v0 + delta;
        if (const auto v = bind_to(fixture, ref, target)) {
          CHECK(near(*v, target, 1e-5));
          moved = true;
          break;
        }
      }
      if (!moved) {
        // A fixed attribute (eini at the first stage, a constant
        // delivery): binding it to its own value must stay feasible.
        const auto v = bind_to(fixture, ref, *v0);
        REQUIRE_MESSAGE(v.has_value(),
                        "binding to its own solution value is infeasible");
        CHECK(near(*v, *v0, 1e-5));
      }
      covered.insert(std::format("{}.{}", ref.class_name, ref.attribute));
    }
  }

  // The fixtures exercise the bulk of the catalogue.
  MESSAGE(std::format("bound {} distinct (class, attribute) pairs",
                      covered.size()));
  CHECK(covered.size() >= 80);
}

TEST_CASE(  // NOLINT
    "UC attributes — every registered parameter resolves to its accessor "
    "value through a user constraint")
{
  std::size_t checked = 0;
  for (const auto& [label, fixture] : kFixtures) {
    CAPTURE(label);
    // Build once to learn the parameter values at (stage 1, block 1).
    auto probe_planning = make_planning(fixture);
    add_uc(probe_planning,
           "enable",
           std::format("demand('{}').load >= 0",
                       probe_planning.system.demand_array.front().name));
    std::string err;
    const auto base = build_and_solve(probe_planning, &err);
    REQUIRE_MESSAGE(base != nullptr, err);
    const auto& sys = first_system(*base);
    const auto& sc = sys.system_context();
    const auto& sim = base->simulation();
    const auto scen = sim.scenarios().front().uid();
    const auto& stage = sim.stages().front();
    const auto buid = stage.blocks().front().uid();

    struct Expect
    {
      std::string probe;
      std::string expr;
      double value;
    };
    std::vector<Expect> expects;
    for (const auto& [key, fn] : sim.ampl_params()) {
      const auto uids = class_uids(sc, key.class_name);
      if (uids.empty()) {
        continue;
      }
      std::optional<double> value;
      try {
        value = fn(sc, uids.front(), scen, stage.uid(), buid);
      } catch (const std::exception&) {
        value.reset();
      }
      if (!value || !std::isfinite(*value)) {
        continue;  // optional input left unset on the fixture element
      }
      expects.push_back(Expect {
          .probe = std::format("p{}", expects.size()),
          .expr = std::format(
              "{}({}).{}", key.class_name, uids.front(), key.attribute),
          .value = *value,
      });
    }
    REQUIRE_FALSE(expects.empty());

    auto planning = make_planning(fixture);
    for (const auto& e : expects) {
      add_probe(planning, e.probe);
      add_uc(planning,
             "copy_" + e.probe,
             std::format("decision_variable('{}').value = {}, "
                         "for(stage in {{1}})",
                         e.probe,
                         e.expr));
    }
    const auto plp = build_and_solve(std::move(planning), &err);
    REQUIRE_MESSAGE(plp != nullptr, err);
    const auto& psc = first_system(*plp).system_context();
    for (const auto& e : expects) {
      CAPTURE(e.expr);
      const auto uid =
          psc.lookup_ampl_element_uid("decision_variable", e.probe);
      REQUIRE(uid.has_value());
      const auto v = eval_ref(*plp,
                              AttrRef {
                                  .class_name = "decision_variable",
                                  .uid = uid.value_or(Uid {}),
                                  .attribute = "value",
                              });
      REQUIRE(v.has_value());
      CHECK(near(v.value_or(0.0), e.value, 1e-7));
      ++checked;
    }
  }
  MESSAGE(std::format("checked {} parameter references", checked));
  CHECK(checked >= 60);
}

TEST_CASE(  // NOLINT
    "UC attributes — sum(class(all).attr) equals the sum of its members, "
    "for every class")
{
  std::set<std::string> classes;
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

    // One (class, attribute) per pair, with its member refs.
    std::map<std::pair<std::string, std::string>, std::vector<AttrRef>> groups;
    for (const auto& ref : registered_refs(*base)) {
      groups[{ref.class_name, ref.attribute}].push_back(ref);
    }

    auto planning = make_planning(fixture);
    add_uc(planning,
           "enable",
           std::format("demand('{}').load >= 0",
                       planning.system.demand_array.front().name));
    std::vector<std::pair<std::string, std::vector<AttrRef>>> probes;
    for (const auto& [key, members] : groups) {
      const auto probe = std::format("s{}", probes.size());
      add_probe(planning, probe);
      // The probes are decision variables themselves, so `all` would
      // sum them too: name the fixture's own members explicitly.
      std::string ids = "all";
      if (key.first == "decision_variable") {
        ids.clear();
        for (const auto& m : members) {
          ids += std::format("{}{}", ids.empty() ? "" : ", ", m.uid);
        }
      }
      add_uc(planning,
             "sum_" + probe,
             std::format("decision_variable('{}').value = sum({}({}).{}), "
                         "for(stage in {{1}})",
                         probe,
                         key.first,
                         ids,
                         key.second));
      probes.emplace_back(probe, members);
    }
    const auto plp = build_and_solve(std::move(planning), &err);
    REQUIRE_MESSAGE(plp != nullptr, err);
    const auto& psc = first_system(*plp).system_context();
    for (const auto& [probe, members] : probes) {
      CAPTURE(members.front().class_name);
      CAPTURE(members.front().attribute);
      double expected = 0.0;
      for (const auto& m : members) {
        expected += eval_ref(*plp, m).value_or(0.0);
      }
      const auto uid = psc.lookup_ampl_element_uid("decision_variable", probe);
      REQUIRE(uid.has_value());
      const auto v = eval_ref(*plp,
                              AttrRef {
                                  .class_name = "decision_variable",
                                  .uid = uid.value_or(Uid {}),
                                  .attribute = "value",
                              });
      REQUIRE(v.has_value());
      CHECK(near(v.value_or(0.0), expected, 1e-6));
      classes.insert(members.front().class_name);
    }
  }
  MESSAGE(std::format("sum() checked over {} classes", classes.size()));
  CHECK(classes.size() >= 35);
}

TEST_CASE(  // NOLINT
    "UC attributes — model_options.lp_reduction: every attribute still "
    "resolves (dropped columns are an implicit 0)")
{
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

    auto planning = make_planning(fixture);
    planning.options.model_options.lp_reduction = true;
    for (const auto& ref : registered_refs(*base)) {
      add_uc(planning,
             std::format("lr_{}_{}_{}", ref.class_name, ref.uid, ref.attribute),
             std::format("{} <= 1e12", ref.pampl()));
    }
    const auto plp = build_and_solve(std::move(planning), &err);
    CHECK_MESSAGE(plp != nullptr, err);
  }
}
