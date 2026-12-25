// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_option_registry.cpp
 * @brief     Central option registry: JSON paths, classes, JSON dump (#1103)
 * @date      2026-12-14
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_option_registry.hpp>
#include <gtopt/option_registry.hpp>
#include <gtopt/planning.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] const DefaultSpec& oreg_spec(std::string_view section,
                                           std::string_view key)
{
  const auto* const it =
      std::ranges::find_if(k_default_specs,
                           [&](const DefaultSpec& s)
                           { return s.section == section && s.key == key; });
  REQUIRE(it != k_default_specs.end());
  return *it;
}

}  // namespace

TEST_CASE("option registry: JSON path of a spec")  // NOLINT
{
  CHECK(option_json_path(oreg_spec("model", "demand-fail-cost"))
        == "model_options.demand_fail_cost");
  CHECK(option_json_path(oreg_spec("sddp", "max-iterations"))
        == "sddp_options.max_iterations");
  CHECK(option_json_path(oreg_spec("cascade", "lazy-base-build"))
        == "cascade_options.lazy_base_build");
  CHECK(option_json_path(oreg_spec("sanity", "bound-check"))
        == "sanity_options.bound_check");
  CHECK(option_section_json_group("planning").empty());
}

TEST_CASE("option registry: classes")  // NOLINT
{
  CHECK(option_class(oreg_spec("model", "demand-fail-cost"))
        == OptionClass::model);
  CHECK(option_class(oreg_spec("model", "scale-objective"))
        == OptionClass::numerical);
  CHECK(option_class(oreg_spec("model", "lp-label-style"))
        == OptionClass::cosmetic);
  CHECK(option_class(oreg_spec("sddp", "convergence-tol"))
        == OptionClass::numerical);
  CHECK(option_class(oreg_spec("sddp", "fcut-log")) == OptionClass::cosmetic);
  CHECK(option_class(oreg_spec("sddp", "api-stop-auth"))
        == OptionClass::security);
  CHECK(option_class(oreg_spec("cascade", "write-level-outputs"))
        == OptionClass::cosmetic);
  CHECK(option_class(oreg_spec("sanity", "bound-check"))
        == OptionClass::cosmetic);
  CHECK(enum_from_name<OptionClass>("security") == OptionClass::security);
}

TEST_CASE("option registry: one entry per spec, JSON round trip")  // NOLINT
{
  const auto& d = builtin_defaults();
  const auto reg = make_option_registry(d);
  REQUIRE(reg.options.size() == k_default_specs.size());
  CHECK(reg.defaults_sha256 == d.sha256());

  const auto text = option_registry_to_json(reg);
  const auto back = daw::json::from_json<OptionRegistry>(text);
  REQUIRE(back.options.size() == reg.options.size());

  std::map<std::string, const OptionRegistryEntry*> by_path;
  std::size_t no_path = 0;
  for (const auto& e : back.options) {
    if (e.json_path.empty()) {
      // k_option_no_json_path: no member in the planning `options` object.
      ++no_path;
    } else {
      CHECK(by_path.emplace(e.json_path, &e).second);  // paths are unique
    }
    CHECK(enum_from_name<OptionClass>(e.cls).has_value());
    CHECK_FALSE(e.doc.empty());
  }
  CHECK(no_path == k_option_no_json_path.size());

  const auto* dfc = by_path.at("model_options.demand_fail_cost");
  CHECK(dfc->section == "model");
  CHECK(dfc->key == "demand-fail-cost");
  CHECK(dfc->type == "real");
  CHECK(dfc->cls == "model");
  CHECK(dfc->default_value == "1000.0");
  CHECK(dfc->min.value_or(-1.0) == doctest::Approx(0.0));
  CHECK_FALSE(dfc->max.has_value());
  CHECK(dfc->unit == "$/MWh");

  const auto* mode = by_path.at("model_options.line_losses_mode");
  CHECK(mode->type == "enum");
  CHECK(std::ranges::contains(mode->choices, std::string {"adaptive"}));
  CHECK_FALSE(mode->min.has_value());

  const auto* alpha = by_path.at("model_options.cvar_alpha");
  CHECK(alpha->max.value_or(-1.0) == doctest::Approx(1.0));
  CHECK(alpha->max_open);
}

/// Registry <-> daw contract coverage: every registry JSON path is a
/// member of the PlanningOptions contract that accepts the spec's built-in
/// default, through the `--set` overlay (unknown keys and wrong value
/// types are errors there).  A spec whose key does not match its JSON
/// field fails here.
TEST_CASE("option registry: every JSON path is in the options contract")
{  // NOLINT
  const auto& d = builtin_defaults();
  for (std::size_t i = 0; i < d.size(); ++i) {
    const auto path = option_json_path(d.specs()[i]);
    CAPTURE(path);
    if (path.empty()) {
      // k_option_no_json_path: CLI-only or per cascade level.
      continue;
    }
    Planning planning {};
    const auto r =
        apply_set_options_checked(planning, {path + "=" + d.text(i)});
    const std::string err = r.has_value() ? std::string {} : r.error();
    CHECK_MESSAGE(r.has_value(), err);
  }
}
