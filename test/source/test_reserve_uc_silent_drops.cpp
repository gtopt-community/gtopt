// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_uc_silent_drops.cpp
 * @brief     Input data that used to be dropped silently
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * #1155: a ReserveProvision with `urmax` (`drmax`) and no
 * `ur_provision_factor` (`dr_provision_factor`) contributed 0 to its
 * zones.  A cap alone now provides at factor 1; an explicit factor 0
 * with a positive cap is honoured and reported by `validate_planning`.
 *
 * #1159: a Commitment with inter-block data (ramps, start-up
 * costs, min up / down, ...) on a non-chronological stage only had an
 * INFO log.  `model_options.uc_nonchronological_data` = warn (default,
 * one warning per run) | error | ignore.  The option is validation-only:
 * the LP is identical for every value.
 *
 * #1178: a user-constraint `reserve_provision(X).up` / `.dn` term whose
 * provision builds no column (no zone requirement in that direction)
 * counted as 0 silently; `validate_planning` now warns once per run.
 *
 * Expected values are hand-computed: 1 h blocks, probability 1, no
 * discounting, scale_objective 1.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

constexpr double rsd_demand = 100.0;  // MW
constexpr double rsd_gcost = 50.0;  // $/MWh
constexpr double rsd_urreq = 50.0;  // MW up requirement
constexpr double rsd_drreq = 20.0;  // MW down requirement
constexpr double rsd_short_cost = 1000.0;  // $/MW shortage
constexpr double rsd_prov_cost = 2.0;  // $/MW provision bid

/// Provision fields under test; unset = absent from the input.
struct RsdProv
{
  std::optional<double> urmax {};
  std::optional<double> ur_factor {};
  std::optional<double> drmax {};
  std::optional<double> dr_factor {};
  bool with_provision {true};
};

[[nodiscard]] Planning rsd_planning(const RsdProv& f)
{
  ReserveProvision rp {
      .uid = Uid {1},
      .name = "rp1",
      .generator = Uid {1},
      .reserve_zones = {SingleId {Uid {1}}},
      .urcost = rsd_prov_cost,
      .drcost = rsd_prov_cost,
  };
  if (f.urmax) {
    rp.urmax = *f.urmax;
  }
  if (f.ur_factor) {
    rp.ur_provision_factor = *f.ur_factor;
  }
  if (f.drmax) {
    rp.drmax = *f.drmax;
  }
  if (f.dr_factor) {
    rp.dr_provision_factor = *f.dr_factor;
  }

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e5;
  opts.model_options.use_single_bus = OptBool {true};
  opts.model_options.scale_objective = OptReal {1.0};

  Planning p {
      .options = std::move(opts),
      .simulation =
          {
              .block_array = {{.uid = Uid {1}, .duration = 1}},
              .stage_array = {{
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              }},
              .scenario_array = {{.uid = Uid {1}}},
          },
      .system =
          {
              .name = "rsd",
              .bus_array = {{.uid = Uid {1}, .name = "b1"}},
              .demand_array = {{
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = rsd_demand,
              }},
              .generator_array = {{
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = rsd_gcost,
                  .capacity = 300.0,
              }},
              .reserve_zone_array = {{
                  .uid = Uid {1},
                  .name = "rz1",
                  .urreq = rsd_urreq,
                  .drreq = rsd_drreq,
                  .urcost = rsd_short_cost,
                  .drcost = rsd_short_cost,
              }},
          },
  };
  if (f.with_provision) {
    p.system.reserve_provision_array = {rp};
  }
  return p;
}

/// Element-wise comparison of two LPs (bounds, costs, coefficients).
[[nodiscard]] bool rsd_same_lp(const LinearInterface& a,
                               const LinearInterface& b)
{
  if (a.get_numrows() != b.get_numrows() || a.get_numcols() != b.get_numcols())
  {
    return false;
  }
  const auto nc = static_cast<int>(a.get_numcols());
  const auto nr = static_cast<int>(a.get_numrows());
  for (int j = 0; j < nc; ++j) {
    if (a.get_col_low()[j] != b.get_col_low()[j]
        || a.get_col_upp()[j] != b.get_col_upp()[j]
        || a.get_col_cost()[j] != b.get_col_cost()[j])
    {
      return false;
    }
  }
  for (int i = 0; i < nr; ++i) {
    if (a.get_row_low()[i] != b.get_row_low()[i]
        || a.get_row_upp()[i] != b.get_row_upp()[i])
    {
      return false;
    }
    for (int j = 0; j < nc; ++j) {
      if (a.get_coeff(RowIndex {i}, ColIndex {j})
          != b.get_coeff(RowIndex {i}, ColIndex {j}))
      {
        return false;
      }
    }
  }
  return true;
}

/// A built (optionally solved) reserve case.
struct RsdBuilt
{
  PlanningLP plp;
  explicit RsdBuilt(const RsdProv& f)
      : plp(rsd_planning(f))
  {
  }
  [[nodiscard]] auto& sys() { return plp.systems().front().front(); }
  [[nodiscard]] auto& li() { return sys().linear_interface(); }
  [[nodiscard]] const auto& scenario()
  {
    return sys().scene().scenarios().front();
  }
  [[nodiscard]] const auto& stage() { return sys().phase().stages().front(); }
  [[nodiscard]] const ReserveProvisionLP& prov()
  {
    return sys().template elements<ReserveProvisionLP>().front();
  }
  [[nodiscard]] const ReserveZoneLP& zone()
  {
    return sys().template elements<ReserveZoneLP>().front();
  }
  [[nodiscard]] std::optional<ColIndex> up_col()
  {
    return prov().lookup_up_provision_col(
        scenario(), stage(), make_uid<Block>(1));
  }
  [[nodiscard]] std::optional<ColIndex> dn_col()
  {
    return prov().lookup_dn_provision_col(
        scenario(), stage(), make_uid<Block>(1));
  }
  /// Requirement row of the zone (up or down) at the single block.
  [[nodiscard]] RowIndex req_row(bool up)
  {
    const auto& rows =
        up ? zone().urequirement_rows() : zone().drequirement_rows();
    REQUIRE_FALSE(rows.empty());
    const auto& brows = rows.begin()->second;
    REQUIRE_FALSE(brows.empty());
    return brows.begin()->second;
  }
  [[nodiscard]] double solve()
  {
    auto status = plp.resolve();
    REQUIRE(status.has_value());
    return li().get_obj_value();
  }
};

/// Messages of @p r stamped with @p family, as (is_error, text).
[[nodiscard]] std::vector<std::pair<bool, std::string>> rsd_findings(
    const ValidationResult& r, std::string_view family)
{
  std::vector<std::pair<bool, std::string>> out;
  for (const auto& d : r.diagnostics()) {
    if (d.meta.family == family) {
      out.emplace_back(d.severity == Severity::error, d.message);
    }
  }
  return out;
}

}  // namespace

TEST_CASE(  // NOLINT
    "ReserveProvision #1155: a cap alone provides at factor 1")
{
  SUBCASE("urmax without ur_provision_factor builds the up column")
  {
    RsdBuilt b {RsdProv {.urmax = 100.0}};
    const auto col = b.up_col();
    REQUIRE(col.has_value());
    if (!col) {
      return;
    }
    CHECK(b.li().get_coeff(b.req_row(/*up=*/true), *col)
          == doctest::Approx(1.0));
    CHECK(b.li().get_col_upp()[*col] == doctest::Approx(100.0));
    // Down direction has neither cap nor factor: still unwired.
    CHECK_FALSE(b.dn_col().has_value());
    // Up requirement met by the provision (2 $/MW) instead of the
    // 1000 $/MW shortage; the down requirement stays short.
    const double expected = (rsd_gcost * rsd_demand)
        + (rsd_prov_cost * rsd_urreq) + (rsd_short_cost * rsd_drreq);
    CHECK(b.solve() == doctest::Approx(expected));
  }

  SUBCASE("drmax without dr_provision_factor builds the down column")
  {
    RsdBuilt b {RsdProv {.drmax = 30.0}};
    const auto col = b.dn_col();
    REQUIRE(col.has_value());
    if (!col) {
      return;
    }
    CHECK(b.li().get_coeff(b.req_row(/*up=*/false), *col)
          == doctest::Approx(1.0));
    CHECK_FALSE(b.up_col().has_value());
    const double expected = (rsd_gcost * rsd_demand)
        + (rsd_short_cost * rsd_urreq) + (rsd_prov_cost * rsd_drreq);
    CHECK(b.solve() == doctest::Approx(expected));
  }

  SUBCASE("both caps alone serve both requirements")
  {
    RsdBuilt b {RsdProv {.urmax = 100.0, .drmax = 30.0}};
    REQUIRE(b.up_col().has_value());
    REQUIRE(b.dn_col().has_value());
    const double expected =
        (rsd_gcost * rsd_demand) + (rsd_prov_cost * (rsd_urreq + rsd_drreq));
    CHECK(b.solve() == doctest::Approx(expected));
  }

  SUBCASE("a cap below the requirement leaves the rest short")
  {
    RsdBuilt b {RsdProv {.urmax = 30.0}};
    const double expected = (rsd_gcost * rsd_demand) + (rsd_prov_cost * 30.0)
        + (rsd_short_cost * (rsd_urreq - 30.0)) + (rsd_short_cost * rsd_drreq);
    CHECK(b.solve() == doctest::Approx(expected));
  }
}

TEST_CASE(  // NOLINT
    "ReserveProvision #1155: LP parity where the default does not apply")
{
  SUBCASE("cap alone == cap + explicit factor 1")
  {
    RsdBuilt a {RsdProv {.urmax = 100.0, .drmax = 30.0}};
    RsdBuilt b {RsdProv {
        .urmax = 100.0, .ur_factor = 1.0, .drmax = 30.0, .dr_factor = 1.0}};
    CHECK(rsd_same_lp(a.li(), b.li()));
    CHECK(a.solve() == doctest::Approx(b.solve()));
  }

  SUBCASE("explicit factor other than 1 is kept")
  {
    RsdBuilt b {RsdProv {.urmax = 100.0, .ur_factor = 0.5}};
    const auto col = b.up_col();
    REQUIRE(col.has_value());
    if (!col) {
      return;
    }
    CHECK(b.li().get_coeff(b.req_row(/*up=*/true), *col)
          == doctest::Approx(0.5));
  }

  SUBCASE("factor without cap: unchanged generator-headroom fallback")
  {
    RsdBuilt b {RsdProv {.ur_factor = 1.0}};
    const auto col = b.up_col();
    REQUIRE(col.has_value());
    if (!col) {
      return;
    }
    // Fallback ceiling = the generation column's upper bound (capacity).
    CHECK(b.li().get_col_upp()[*col] == doctest::Approx(300.0));
  }

  SUBCASE("neither cap nor factor: no column, same LP as no provision")
  {
    RsdBuilt a {RsdProv {}};
    RsdBuilt none {RsdProv {.with_provision = false}};
    CHECK_FALSE(a.up_col().has_value());
    CHECK_FALSE(a.dn_col().has_value());
    CHECK(rsd_same_lp(a.li(), none.li()));
  }

  SUBCASE("explicit factor 0 with a cap: direction not built")
  {
    RsdBuilt a {RsdProv {.urmax = 100.0, .ur_factor = 0.0}};
    RsdBuilt none {RsdProv {.with_provision = false}};
    CHECK_FALSE(a.up_col().has_value());
    CHECK(rsd_same_lp(a.li(), none.li()));
  }
}

TEST_CASE(  // NOLINT
    "ReserveProvision #1155: validation warns on factor 0 with a cap")
{
  const auto findings = [](const RsdProv& f)
  {
    auto p = rsd_planning(f);
    return rsd_findings(validate_planning(p), "reserve_provision_factors");
  };

  SUBCASE("ur_provision_factor = 0 with urmax > 0")
  {
    const auto r = findings(RsdProv {.urmax = 100.0, .ur_factor = 0.0});
    REQUIRE(r.size() == 1);
    CHECK_FALSE(r.front().first);  // warning, not error
    CHECK(r.front().second.contains("ReserveProvision 'rp1'"));
    CHECK(r.front().second.contains("ur_provision_factor = 0"));
    CHECK(r.front().second.contains("urmax"));
  }

  SUBCASE("dr_provision_factor = 0 with drmax > 0")
  {
    const auto r = findings(RsdProv {.drmax = 30.0, .dr_factor = 0.0});
    REQUIRE(r.size() == 1);
    CHECK(r.front().second.contains("dr_provision_factor = 0"));
  }

  SUBCASE("quiet: cap alone, factor 1, cap 0 + factor 0, nothing")
  {
    CHECK(findings(RsdProv {.urmax = 100.0}).empty());
    CHECK(findings(RsdProv {.urmax = 100.0, .ur_factor = 1.0}).empty());
    CHECK(findings(RsdProv {.urmax = 0.0, .ur_factor = 0.0}).empty());
    CHECK(findings(RsdProv {}).empty());
  }

  SUBCASE("JSON input: same warning")
  {
    auto p = parse_planning_json(R"({
      "options": {"model_options": {"use_single_bus": true}},
      "simulation": {
        "block_array": [{"uid": 1, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
        "scenario_array": [{"uid": 1}]},
      "system": {"name": "rsd_json",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "generator_array": [{"uid": 1, "name": "g1", "bus": 1,
                             "gcost": 10, "capacity": 100}],
        "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 50}],
        "reserve_zone_array": [{"uid": 1, "name": "rz", "urreq": 10}],
        "reserve_provision_array": [{"uid": 1, "name": "rp_json",
          "generator": "g1", "reserve_zones": ["rz"], "urmax": 20,
          "ur_provision_factor": 0}]}})");
    const auto r =
        rsd_findings(validate_planning(p), "reserve_provision_factors");
    REQUIRE(r.size() == 1);
    CHECK(r.front().second.contains("'rp_json'"));
  }
}

namespace
{

/// One-bus case with @p n_uc committed generators (g1..gN, each with
/// `uc_extra` on its Commitment), 3 blocks, stage flags @p stage_extra
/// and model options @p mo_extra.
[[nodiscard]] std::string ucnc_case(int n_uc,
                                    std::string_view uc_extra,
                                    std::string_view stage_extra = "",
                                    std::string_view mo_extra = "")
{
  std::string gens;
  std::string ucs;
  for (int k = 1; k <= n_uc; ++k) {
    gens += std::format(
        R"({}{{"uid": {}, "name": "g{}", "bus": 1, "gcost": {},
            "capacity": 100}})",
        k == 1 ? "" : ",\n",
        k,
        k,
        10 * k);
    ucs += std::format(
        R"({}{{"uid": {}, "name": "uc_g{}", "generator": {}, "pmin": 10,
            "noload_cost": 5 {}}})",
        k == 1 ? "" : ",\n",
        k,
        k,
        k,
        uc_extra);
  }
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
               "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 1000,
                                  "scale_objective": 1 {}}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                    {{"uid": 3, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 3 {}}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "ucnc",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1,
                       "lmax": [[20, 90, 30]]}}],
    "generator_array": [{}],
    "commitment_array": [{}]}}
}})",
      mo_extra,
      stage_extra,
      gens,
      ucs);
}

[[nodiscard]] std::vector<std::pair<bool, std::string>> ucnc_findings(
    const std::string& json)
{
  auto p = parse_planning_json(json);
  return rsd_findings(validate_planning(p), "uc_nonchronological_data");
}

}  // namespace

TEST_CASE(  // NOLINT
    "Commitment #1159: inter-block data on a non-chronological stage")
{
  SUBCASE("default warn: one warning naming the commitment and field")
  {
    const auto r = ucnc_findings(ucnc_case(1, R"(, "ramp_up": 20)"));
    REQUIRE(r.size() == 1);
    CHECK_FALSE(r.front().first);
    const auto& m = r.front().second;
    CHECK(m.contains("1 Commitment(s)"));
    CHECK(m.contains("'uc_g1' (ramp_up)"));
    CHECK(m.contains("stage uid=1"));
    CHECK(m.contains("uc_nonchronological_data"));
  }

  SUBCASE("every inter-block field is reported")
  {
    const auto r = ucnc_findings(ucnc_case(1,
                                           R"(, "ramp_down": 20,
      "startup_ramp": 50, "shutdown_ramp": 50, "startup_cost": 100,
      "shutdown_cost": 10, "min_up_time": 2, "min_down_time": 2,
      "max_starts": 3, "initial_power": 40)"));
    REQUIRE(r.size() == 1);
    const auto& m = r.front().second;
    for (const std::string_view f :
         {
             "ramp_down",
             "startup_ramp",
             "shutdown_ramp",
             "startup_cost",
             "shutdown_cost",
             "min_up_time",
             "min_down_time",
             "max_starts/min_starts",
             "initial_power",
         })
    {
      CAPTURE(f);
      CHECK(m.contains(f));
    }
  }

  SUBCASE("explicit warn equals the default")
  {
    const auto a = ucnc_findings(ucnc_case(1, R"(, "ramp_up": 20)"));
    const auto b =
        ucnc_findings(ucnc_case(1,
                                R"(, "ramp_up": 20)",
                                "",
                                R"(, "uc_nonchronological_data": "warn")"));
    CHECK(a == b);
  }

  SUBCASE("error rejects the case")
  {
    auto p = parse_planning_json(
        ucnc_case(1,
                  R"(, "min_up_time": 2)",
                  "",
                  R"(, "uc_nonchronological_data": "error")"));
    const auto res = validate_planning(p);
    CHECK_FALSE(res.ok());
    const auto r = rsd_findings(res, "uc_nonchronological_data");
    REQUIRE(r.size() == 1);
    CHECK(r.front().first);
    CHECK(r.front().second.contains("'uc_g1' (min_up_time)"));
  }

  SUBCASE("ignore is silent")
  {
    CHECK(ucnc_findings(ucnc_case(1,
                                  R"(, "ramp_up": 20)",
                                  "",
                                  R"(, "uc_nonchronological_data": "ignore")"))
              .empty());
  }

  SUBCASE("unknown value is an error")
  {
    const auto r =
        ucnc_findings(ucnc_case(1,
                                R"(, "ramp_up": 20)",
                                "",
                                R"(, "uc_nonchronological_data": "warning")"));
    REQUIRE(r.size() == 1);
    CHECK(r.front().first);
    CHECK(r.front().second.contains("must be 'warn', 'error' or 'ignore'"));
  }

  SUBCASE("chronological stage: nothing to report")
  {
    CHECK(ucnc_findings(ucnc_case(1,
                                  R"(, "ramp_up": 20)",
                                  R"(, "chronological": true)",
                                  R"(, "uc_nonchronological_data": "error")"))
              .empty());
  }

  SUBCASE("no inter-block data (pmin / no-load, zero start cost): quiet")
  {
    CHECK(ucnc_findings(ucnc_case(1, "")).empty());
    CHECK(ucnc_findings(ucnc_case(1, R"(, "startup_cost": 0)")).empty());
  }

  SUBCASE("many commitments: ONE warning, count + first five + rest")
  {
    const auto r = ucnc_findings(ucnc_case(7, R"(, "ramp_up": 20)"));
    REQUIRE(r.size() == 1);
    const auto& m = r.front().second;
    CHECK(m.contains("7 Commitment(s)"));
    CHECK(m.contains("'uc_g1'"));
    CHECK(m.contains("'uc_g5'"));
    CHECK_FALSE(m.contains("'uc_g6'"));
    CHECK(m.contains("... and 2 more"));
  }

  SUBCASE("--set model_options.uc_nonchronological_data=error")
  {
    auto p = parse_planning_json(ucnc_case(1, R"(, "ramp_up": 20)"));
    const auto set = apply_set_options_checked(
        p, {"model_options.uc_nonchronological_data=error"});
    REQUIRE(set.has_value());
    CHECK(p.options.model_options.uc_nonchronological_data.value_or("")
          == "error");
    const auto res = validate_planning(p);
    CHECK_FALSE(res.ok());
  }
}

TEST_CASE(  // NOLINT
    "Commitment #1159: the option never changes the LP")
{
  const auto build = [](const std::string& json)
  {
    Planning base;
    base.merge(parse_planning_json(json));
    return PlanningLP(std::move(base));
  };

  SUBCASE("warn / error / ignore build the same LP")
  {
    auto w = build(ucnc_case(2, R"(, "ramp_up": 20)"));
    auto i = build(ucnc_case(2,
                             R"(, "ramp_up": 20)",
                             "",
                             R"(, "uc_nonchronological_data": "ignore")"));
    auto e = build(ucnc_case(2,
                             R"(, "ramp_up": 20)",
                             "",
                             R"(, "uc_nonchronological_data": "error")"));
    auto& lw = w.systems().front().front().linear_interface();
    CHECK(rsd_same_lp(lw, i.systems().front().front().linear_interface()));
    CHECK(rsd_same_lp(lw, e.systems().front().front().linear_interface()));
  }

  SUBCASE("non-chronological: ramp data is dropped (same LP as without)")
  {
    auto with = build(ucnc_case(1, R"(, "ramp_up": 20, "min_up_time": 2)"));
    auto without = build(ucnc_case(1, ""));
    CHECK(rsd_same_lp(with.systems().front().front().linear_interface(),
                      without.systems().front().front().linear_interface()));
  }

  SUBCASE("chronological: ramp data builds rows")
  {
    auto with =
        build(ucnc_case(1, R"(, "ramp_up": 20)", R"(, "chronological": true)"));
    auto without = build(ucnc_case(1, "", R"(, "chronological": true)"));
    CHECK(with.systems().front().front().linear_interface().get_numrows()
          > without.systems().front().front().linear_interface().get_numrows());
  }
}

namespace
{

/// One-bus case with two reserve provisions (rp1 on g1, rp2 on g2), both
/// in zone `rz` whose requirement fields are @p zone_extra, and one user
/// constraint per entry of @p exprs (named c1, c2, ...).
[[nodiscard]] std::string urt_case(std::string_view zone_extra,
                                   const std::vector<std::string>& exprs)
{
  std::string ucs;
  for (std::size_t k = 0; k < exprs.size(); ++k) {
    ucs += std::format(R"({}{{"uid": {}, "name": "c{}", "expression": "{}"}})",
                       k == 0 ? "" : ",\n",
                       k + 1,
                       k + 1,
                       exprs[k]);
  }
  return std::format(
      R"({{
  "options": {{"model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 1000,
                                  "scale_objective": 1}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "urt",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": 50}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100}},
      {{"uid": 2, "name": "g2", "bus": 1, "gcost": 20, "capacity": 100}}],
    "reserve_zone_array": [{{"uid": 1, "name": "rz" {}}}],
    "reserve_provision_array": [
      {{"uid": 1, "name": "rp1", "generator": "g1", "reserve_zones": ["rz"],
        "urmax": 20, "drmax": 20}},
      {{"uid": 2, "name": "rp2", "generator": "g2", "reserve_zones": ["rz"],
        "urmax": 20, "drmax": 20}}],
    "user_constraint_array": [{}]}}
}})",
      zone_extra,
      ucs);
}

[[nodiscard]] std::vector<std::pair<bool, std::string>> urt_findings(
    std::string_view zone_extra, const std::vector<std::string>& exprs)
{
  auto p = parse_planning_json(urt_case(zone_extra, exprs));
  return rsd_findings(validate_planning(p), "user_constraint_reserve_terms");
}

}  // namespace

TEST_CASE(  // NOLINT
    "UserConstraint #1178: reserve terms that build no column are reported")
{
  const std::string up_both =
      "reserve_provision('rp1').up + reserve_provision('rp2').up"
      " - generator('g1').generation >= 0";

  SUBCASE("zone without requirement: ONE warning, every term lost")
  {
    const auto r = urt_findings("", {up_both});
    REQUIRE(r.size() == 1);
    CHECK_FALSE(r.front().first);  // warning, not error
    const auto& m = r.front().second;
    CHECK(m.contains("1 UserConstraint(s)"));
    CHECK(m.contains("'c1' (2 of 2 reserve terms"));
    CHECK(m.contains("reserve_provision('rp1').up"));
    CHECK(m.contains("none of its reserve zones has an up requirement"));
    CHECK(m.contains("1 of them lose EVERY reserve term"));
    CHECK(m.contains("urreq / drreq (0 is enough)"));
  }

  SUBCASE("a requirement of 0 builds the columns: quiet")
  {
    CHECK(urt_findings(R"(, "urreq": 0, "drreq": 0)", {up_both}).empty());
  }

  SUBCASE("urmin alone is a requirement: quiet")
  {
    CHECK(urt_findings(R"(, "urmin": 5)", {up_both}).empty());
  }

  SUBCASE("down requirement only: the up terms are reported, dn is not")
  {
    CHECK(urt_findings(R"(, "drreq": 10)", {"reserve_provision('rp1').dn >= 0"})
              .empty());
    const auto r = urt_findings(
        R"(, "drreq": 10)",
        {"reserve_provision('rp1').up + reserve_provision('rp1').dn >= 1"});
    REQUIRE(r.size() == 1);
    const auto& m = r.front().second;
    CHECK(m.contains("'c1' (1 of 2 reserve terms"));
    CHECK_FALSE(m.contains("lose EVERY"));
  }

  SUBCASE("aliases, uid ids and named sums are followed")
  {
    const auto r = urt_findings("",
                                {"reserve_provision('rp1').uprovision >= 0",
                                 "reserve_provision(2).down >= 0",
                                 "sum(reserve_provision('rp1', 'rp2').up) >= 0",
                                 "sum(reserve_provision(all).dn) >= 0"});
    REQUIRE(r.size() == 1);
    const auto& m = r.front().second;
    CHECK(m.contains("4 UserConstraint(s)"));
    CHECK(m.contains("'c1'"));
    CHECK(m.contains("'c2'"));
    CHECK(m.contains("'c3' (2 of 2"));
    CHECK(m.contains("'c4' (1 of 1"));
    CHECK(m.contains("4 of them lose EVERY reserve term"));
  }

  SUBCASE("many constraints: first five + rest")
  {
    const std::vector<std::string> exprs(7, "reserve_provision('rp1').up >= 0");
    const auto r = urt_findings("", exprs);
    REQUIRE(r.size() == 1);
    const auto& m = r.front().second;
    CHECK(m.contains("7 UserConstraint(s)"));
    CHECK(m.contains("'c5'"));
    CHECK_FALSE(m.contains("'c6' ("));
    CHECK(m.contains("; ... and 2 more"));
  }

  SUBCASE("no reserve term or no unbuilt provision: quiet")
  {
    CHECK(urt_findings("", {"generator('g1').generation >= 0"}).empty());
    CHECK(urt_findings(R"(, "urreq": 10, "drreq": 10)", {up_both}).empty());
  }
}

TEST_CASE(  // NOLINT
    "UserConstraint #1178: the warning matches what the LP builds")
{
  const auto up_col = [](std::string_view zone_extra)
  {
    Planning base;
    base.merge(parse_planning_json(
        urt_case(zone_extra, {"reserve_provision('rp1').up >= 0"})));
    PlanningLP plp(std::move(base));
    auto& sys = plp.systems().front().front();
    const auto& rp = sys.template elements<ReserveProvisionLP>().front();
    return rp
        .lookup_up_provision_col(sys.scene().scenarios().front(),
                                 sys.phase().stages().front(),
                                 make_uid<Block>(1))
        .has_value();
  };
  CHECK_FALSE(up_col(""));  // no requirement: no column (warned)
  CHECK(up_col(R"(, "urreq": 0)"));  // requirement 0: column built (quiet)
}

namespace
{

/// Two-bus case with @p n_lc LineCommitments (lc1..lcN, each on its own
/// parallel line l1..lN between b1 and b2), stage flags @p stage_extra,
/// LineCommitment flags @p lc_extra and model options @p mo_extra.
[[nodiscard]] std::string lcnc_case(int n_lc,
                                    std::string_view stage_extra = "",
                                    std::string_view lc_extra = "",
                                    std::string_view mo_extra = "")
{
  std::string lines;
  std::string lcs;
  for (int k = 1; k <= n_lc; ++k) {
    lines += std::format(
        R"({}{{"uid": {}, "name": "l{}", "bus_a": "b1", "bus_b": "b2",
            "reactance": 0.05, "tmax_ab": 200, "tmax_ba": 200}})",
        k == 1 ? "" : ",\n",
        k,
        k);
    lcs += std::format(R"({}{{"uid": {}, "name": "lc{}", "line": "l{}" {}}})",
                       k == 1 ? "" : ",\n",
                       k,
                       k,
                       k,
                       lc_extra);
  }
  return std::format(
      R"({{
  "options": {{"annual_discount_rate": 0.0,
               "model_options": {{"use_single_bus": false,
                                  "use_kirchhoff": false,
                                  "demand_fail_cost": 1000,
                                  "scale_objective": 1 {}}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1 {}}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "lcnc",
    "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": "b1",
                          "gcost": 10, "capacity": 500}}],
    "demand_array": [{{"uid": 1, "name": "d2", "bus": "b2", "lmax": 100}}],
    "line_array": [{}],
    "line_commitment_array": [{}]}}
}})",
      mo_extra,
      stage_extra,
      lines,
      lcs);
}

[[nodiscard]] std::vector<std::pair<bool, std::string>> lcnc_findings(
    const std::string& json)
{
  auto p = parse_planning_json(json);
  return rsd_findings(validate_planning(p), "uc_nonchronological_data");
}

}  // namespace

TEST_CASE(  // NOLINT
    "LineCommitment #1181: a non-chronological stage builds no switching")
{
  SUBCASE("default warn: one warning naming the LineCommitment")
  {
    const auto r = lcnc_findings(lcnc_case(1));
    REQUIRE(r.size() == 1);
    CHECK_FALSE(r.front().first);
    const auto& m = r.front().second;
    CHECK(m.contains("1 LineCommitment(s)"));
    CHECK(m.contains("'lc1'"));
    CHECK(m.contains("stage uid=1"));
    CHECK(m.contains("line stays closed"));
    CHECK(m.contains("uc_nonchronological_data"));
  }

  SUBCASE("error rejects the case")
  {
    auto p = parse_planning_json(
        lcnc_case(1, "", "", R"(, "uc_nonchronological_data": "error")"));
    const auto res = validate_planning(p);
    CHECK_FALSE(res.ok());
    const auto r = rsd_findings(res, "uc_nonchronological_data");
    REQUIRE(r.size() == 1);
    CHECK(r.front().first);
    CHECK(r.front().second.contains("'lc1'"));
  }

  SUBCASE("ignore is silent")
  {
    CHECK(lcnc_findings(
              lcnc_case(1, "", "", R"(, "uc_nonchronological_data": "ignore")"))
              .empty());
  }

  SUBCASE("chronological stage or inactive row: nothing to report")
  {
    CHECK(lcnc_findings(lcnc_case(1, R"(, "chronological": true)")).empty());
    CHECK(lcnc_findings(lcnc_case(1, "", R"(, "active": 0)")).empty());
  }

  SUBCASE("many LineCommitments: ONE warning, count + first five + rest")
  {
    const auto r = lcnc_findings(lcnc_case(7));
    REQUIRE(r.size() == 1);
    const auto& m = r.front().second;
    CHECK(m.contains("7 LineCommitment(s)"));
    CHECK(m.contains("'lc5'"));
    CHECK_FALSE(m.contains("'lc6'"));
    CHECK(m.contains(", ... and 2 more"));
  }

  SUBCASE("non-chronological: the LP is the same as without the row")
  {
    const auto build = [](const std::string& json)
    {
      Planning base;
      base.merge(parse_planning_json(json));
      return PlanningLP(std::move(base));
    };
    auto with = build(lcnc_case(1));
    auto chrono = build(lcnc_case(1, R"(, "chronological": true)"));
    auto without = build(lcnc_case(1, "", R"(, "active": 0)"));
    CHECK(rsd_same_lp(with.systems().front().front().linear_interface(),
                      without.systems().front().front().linear_interface()));
    CHECK(chrono.systems().front().front().linear_interface().get_numcols()
          > with.systems().front().front().linear_interface().get_numcols());
  }
}

TEST_CASE(  // NOLINT
    "Commitment #1200: the non-chronological note is logged once per run")
{
  gtopt::test::LogCapture logs;
  const auto before = CommitmentLP::block_note_count();
  // Three rebuilds of a 2-commitment case on a non-chronological stage:
  // the per-instance note used to repeat for every rebuilt LP.
  for (int k = 0; k < 3; ++k) {
    Planning base;
    base.merge(parse_planning_json(ucnc_case(2, R"(, "ramp_up": 20)")));
    const PlanningLP plp(std::move(base));
  }
  CHECK(CommitmentLP::block_note_count() >= before + 6);
  const auto msgs = logs.messages();
  const auto notes = std::ranges::count_if(
      msgs,
      [](const std::string& m)
      { return m.contains("uses the per-block formulation"); });
  // Once per process: zero here when an earlier test already logged it.
  CHECK(notes <= 1);
  if (before == 0) {
    CHECK(notes == 1);
  }
}
