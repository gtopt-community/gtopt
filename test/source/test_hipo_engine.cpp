/**
 * @file      test_hipo_engine.cpp
 * @brief     SolverOptions::hipo_engine reaches HiGHS through every layer
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `hipo_engine` selects the HiPO engine of the gtopt HiGHS fork.  `auto`
 * (unset) is gtopt's choice, `adaptive`; the option must survive the option
 * layers, the derived MIP-start options, a clone, a reload and an earlier
 * bundle that asked for the other engine.
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/mip_start_dive.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "native_option_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// A HiGHS backend with the `hipo_engine` option (the gtopt fork), or null.
[[nodiscard]] std::unique_ptr<SolverBackend> make_engine_backend()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("HiGHS plugin not available — skipping");
    return nullptr;
  }
  auto backend = reg.create("highs");
  if (!backend->get_native_option("hipo_engine").has_value()) {
    MESSAGE("This HiGHS has a single HiPO engine — skipping");
    return nullptr;
  }
  return backend;
}

[[nodiscard]] std::string engine_of(const SolverBackend& backend)
{
  return solver_test::native_text(backend.get_native_option("hipo_engine"));
}

}  // namespace

TEST_CASE("resolve_hipo_engine: auto and unset are adaptive")  // NOLINT
{
  static_assert(resolve_hipo_engine(std::nullopt) == HipoEngine::adaptive);
  static_assert(resolve_hipo_engine(HipoEngine::automatic)
                == HipoEngine::adaptive);
  static_assert(resolve_hipo_engine(HipoEngine::v1) == HipoEngine::v1);
  static_assert(resolve_hipo_engine(HipoEngine::adaptive)
                == HipoEngine::adaptive);
  CHECK(resolve_hipo_engine(std::nullopt) == HipoEngine::adaptive);
}

TEST_CASE("hipo_engine survives the option layers")  // NOLINT
{
  const SolverOptions v1 {
      .hipo_engine = HipoEngine::v1,
  };

  SUBCASE("overlay, merge and merge_pass carry it")
  {
    SolverOptions overlaid;
    overlaid.overlay(v1);
    CHECK(overlaid.hipo_engine == HipoEngine::v1);

    SolverOptions merged;
    merged.merge(v1);
    CHECK(merged.hipo_engine == HipoEngine::v1);

    SolverOptions passed;
    passed.merge_pass(v1);
    CHECK(passed.hipo_engine == HipoEngine::v1);
  }

  SUBCASE("a layer that leaves it unset does not erase it")
  {
    SolverOptions base = v1;
    base.overlay(SolverOptions {});
    CHECK(base.hipo_engine == HipoEngine::v1);
    base.merge_pass(SolverOptions {});
    CHECK(base.hipo_engine == HipoEngine::v1);
  }

  SUBCASE("the MIP-start verify LP and the cold fixed LP keep it")
  {
    CHECK(make_verify_lp_options(v1, MipStartDive {}).hipo_engine
          == HipoEngine::v1);
    CHECK(cold_fixed_lp_options(v1, "highs", mip_polish_barrier_min_rows)
              .hipo_engine
          == HipoEngine::v1);
  }
}

TEST_CASE("hipo_engine reaches HiGHS")  // NOLINT
{
  const auto backend = make_engine_backend();
  if (!backend) {
    return;
  }
  SolverOptions opts {
      .algorithm = LPAlgo::barrier,
      .barrier_solver = BarrierSolver::hipo,
  };

  SUBCASE("unset is adaptive, also after a bundle that asked for v1")
  {
    backend->apply_options(opts);
    CHECK(engine_of(*backend) == "adaptive");
    for (const bool reset : {true, false}) {
      CAPTURE(reset);
      opts.reset_native_params = reset;
      opts.hipo_engine = HipoEngine::v1;
      backend->apply_options(opts);
      CHECK(engine_of(*backend) == "v1");
      opts.hipo_engine.reset();
      backend->apply_options(opts);
      CHECK(engine_of(*backend) == "adaptive");
    }
  }

  SUBCASE("a clone keeps it")
  {
    opts.hipo_engine = HipoEngine::v1;
    backend->apply_options(opts);
    const auto copy = backend->clone();
    REQUIRE(copy != nullptr);
    CHECK(engine_of(*copy) == "v1");
  }

  SUBCASE("the options file wins over auto, an explicit value over the file")
  {
    const auto dir = gtopt::test::unique_test_dir("hipo_engine");
    std::filesystem::create_directories(dir);
    const auto file = std::filesystem::path {dir} / "highs.opts";
    {
      std::ofstream out(file);
      out << "hipo_engine = v1\n";
    }
    opts.param_file = file.string();
    backend->apply_options(opts);
    CHECK(engine_of(*backend) == "v1");
    opts.hipo_engine = HipoEngine::adaptive;
    backend->apply_options(opts);
    CHECK(engine_of(*backend) == "adaptive");
    std::filesystem::remove_all(dir);
  }
}
