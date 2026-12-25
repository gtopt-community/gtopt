// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_mip_root_diving.cpp
 * @brief     SolverOptions::mip_root_diving through the layers and in HiGHS
 */

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "native_option_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr auto k_dive_option = "mip_heuristic_root_diving";

/// A HiGHS backend, or null when the plugin is not there.
[[nodiscard]] std::unique_ptr<SolverBackend> make_highs_backend()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("HiGHS plugin not available — skipping");
    return nullptr;
  }
  return reg.create("highs");
}

[[nodiscard]] std::string dive_of(const SolverBackend& backend)
{
  return solver_test::native_text(backend.get_native_option(k_dive_option));
}

}  // namespace

TEST_CASE("mip_root_diving survives the option layers")  // NOLINT
{
  const SolverOptions early {
      .mip_root_diving = MipRootDiving::early,
  };

  SUBCASE("a pass block wins when set, and only then")
  {
    SolverOptions base {
        .mip_root_diving = MipRootDiving::late,
    };
    base.merge_pass(SolverOptions {});
    CHECK(base.mip_root_diving == MipRootDiving::late);
    base.merge_pass(early);
    CHECK(base.mip_root_diving == MipRootDiving::early);
  }

  SUBCASE("merge and overlay: a set field wins, an unset one keeps")
  {
    SolverOptions unset;
    unset.merge(early);
    CHECK(unset.mip_root_diving == MipRootDiving::early);
    SolverOptions off {
        .mip_root_diving = MipRootDiving::off,
    };
    off.merge(SolverOptions {});
    CHECK(off.mip_root_diving == MipRootDiving::off);
    off.overlay(SolverOptions {});
    CHECK(off.mip_root_diving == MipRootDiving::off);
    off.overlay(early);
    CHECK(off.mip_root_diving == MipRootDiving::early);
  }
}

TEST_CASE("mip_root_diving is safe on every HiGHS")  // NOLINT
{
  const auto backend = make_highs_backend();
  if (!backend) {
    return;
  }
  // Without the option (older fork, plain HiGHS) nothing is set and nothing
  // fails; with it, the value arrives.
  const bool supported = backend->get_native_option(k_dive_option).has_value();
  SolverOptions opts;
  for (const auto& [mode, native] :
       {
           std::pair {MipRootDiving::early, "1"},
           std::pair {MipRootDiving::late, "2"},
           std::pair {MipRootDiving::off, "0"},
           std::pair {MipRootDiving::automatic, "-1"},
       })
  {
    opts.mip_root_diving = mode;
    CHECK_NOTHROW(backend->apply_options(opts));
    if (supported) {
      CHECK(dive_of(*backend) == native);
    }
  }
}

TEST_CASE("mip_root_diving: file, explicit value and reset")  // NOLINT
{
  const auto backend = make_highs_backend();
  if (!backend) {
    return;
  }
  if (!backend->get_native_option(k_dive_option).has_value()) {
    MESSAGE("This HiGHS has no root dive — skipping");
    return;
  }
  SolverOptions opts;

  SUBCASE("unset is auto, also after a bundle that asked for a dive")
  {
    opts.mip_root_diving = MipRootDiving::early;
    backend->apply_options(opts);
    CHECK(dive_of(*backend) == "1");
    opts.mip_root_diving.reset();
    backend->apply_options(opts);
    CHECK(dive_of(*backend) == "-1");
  }

  SUBCASE("a clone keeps it")
  {
    opts.mip_root_diving = MipRootDiving::late;
    backend->apply_options(opts);
    const auto copy = backend->clone();
    REQUIRE(copy != nullptr);
    CHECK(dive_of(*copy) == "2");
  }

  SUBCASE("the options file wins over auto, an explicit value over the file")
  {
    const auto dir = gtopt::test::unique_test_dir("mip_root_diving");
    std::filesystem::create_directories(dir);
    const auto file = std::filesystem::path {dir} / "highs.opts";
    {
      std::ofstream out(file);
      out << k_dive_option << " = 2\n";
    }
    opts.param_file = file.string();
    backend->apply_options(opts);
    CHECK(dive_of(*backend) == "2");
    opts.mip_root_diving = MipRootDiving::off;
    backend->apply_options(opts);
    CHECK(dive_of(*backend) == "0");
    std::filesystem::remove_all(dir);
  }
}
