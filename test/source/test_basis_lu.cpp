// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_basis_lu.cpp
 * @brief     SolverOptions::basis_lu: gtopt-lu active in HiGHS by default
 */

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/mps_reader.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "native_option_test_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr auto k_lu_option = "simplex_lu_backend";

[[nodiscard]] std::string lu_of(const SolverBackend& backend)
{
  return solver_test::native_text(backend.get_native_option(k_lu_option));
}

/// A HiGHS backend that runs gtopt-lu when asked for it, or null.
[[nodiscard]] std::unique_ptr<SolverBackend> make_gtlu_backend()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("HiGHS plugin not available — skipping");
    return nullptr;
  }
  auto backend = reg.create("highs");
  backend->apply_options(SolverOptions {
      .basis_lu = BasisLu::gtlu,
  });
  if (lu_of(*backend) != "gtlu_basis") {
    MESSAGE("This HiGHS was built without gtopt-lu — skipping");
    return nullptr;
  }
  return backend;
}

}  // namespace

TEST_CASE("resolve_basis_lu: auto is gtlu for an LP, native for a MIP")
{
  for (const bool mip : {false, true}) {
    CAPTURE(mip);
    const auto expected = mip ? BasisLu::native : BasisLu::gtlu;
    CHECK(resolve_basis_lu(std::nullopt, mip) == expected);
    CHECK(resolve_basis_lu(BasisLu::automatic, mip) == expected);
    CHECK(resolve_basis_lu(BasisLu::native, mip) == BasisLu::native);
    CHECK(resolve_basis_lu(BasisLu::gtlu, mip) == BasisLu::gtlu);
  }
}

TEST_CASE("basis_lu survives the option layers")  // NOLINT
{
  const SolverOptions native {
      .basis_lu = BasisLu::native,
  };
  SolverOptions merged;
  merged.merge(native);
  CHECK(merged.basis_lu == BasisLu::native);
  merged.merge_pass(SolverOptions {});
  CHECK(merged.basis_lu == BasisLu::native);
  SolverOptions overlaid;
  overlaid.overlay(native);
  CHECK(overlaid.basis_lu == BasisLu::native);
  overlaid.overlay(SolverOptions {});
  CHECK(overlaid.basis_lu == BasisLu::native);
}

TEST_CASE("basis_lu: gtopt activates gtopt-lu in HiGHS")  // NOLINT
{
  const auto backend = make_gtlu_backend();
  if (!backend) {
    return;
  }
  SolverOptions opts;

  SUBCASE("by default, also after a bundle that asked for native")
  {
    backend->apply_options(opts);
    CHECK(lu_of(*backend) == "gtlu_basis");
    opts.basis_lu = BasisLu::native;
    backend->apply_options(opts);
    CHECK(lu_of(*backend) == "highs");
    opts.basis_lu.reset();
    backend->apply_options(opts);
    CHECK(lu_of(*backend) == "gtlu_basis");
  }

  SUBCASE("the crossover keeps the LU of HiGHS, unless the file says so")
  {
    const auto crossover_lu = [&]
    {
      return solver_test::native_text(
          backend->get_native_option("crossover_lu_backend"));
    };
    for (const auto lu : {BasisLu::automatic, BasisLu::gtlu, BasisLu::native}) {
      opts.basis_lu = lu;
      backend->apply_options(opts);
      CHECK(crossover_lu() == "highs");
    }
    const auto dir = gtopt::test::unique_test_dir("crossover_lu");
    std::filesystem::create_directories(dir);
    const auto file = std::filesystem::path {dir} / "highs.opts";
    {
      std::ofstream out(file);
      out << "crossover_lu_backend = gtlu\n";
    }
    opts.basis_lu = BasisLu::gtlu;
    opts.param_file = file.string();
    backend->apply_options(opts);
    CHECK(crossover_lu() == "gtlu");
    std::filesystem::remove_all(dir);
  }

  SUBCASE("auto follows the model at each solve")
  {
    backend->apply_options(opts);
    backend->add_col(0.0, 1.5, -1.0);
    backend->initial_solve();
    CHECK(lu_of(*backend) == "gtlu_basis");
    CHECK(backend->obj_value() == doctest::Approx(-1.5));

    backend->set_integer(0);  // no apply_options in between
    backend->initial_solve();
    CHECK(lu_of(*backend) == "highs");
    CHECK(backend->obj_value() == doctest::Approx(-1.0));

    CHECK(backend->relax_all_integers() == 1);
    backend->resolve();
    CHECK(lu_of(*backend) == "gtlu_basis");
    CHECK(backend->obj_value() == doctest::Approx(-1.5));
  }

  SUBCASE("on a MIP an explicit gtlu and the options file stay")
  {
    backend->add_col(0.0, 1.5, -1.0);
    backend->set_integer(0);
    opts.basis_lu = BasisLu::gtlu;
    backend->apply_options(opts);
    backend->initial_solve();
    CHECK(lu_of(*backend) == "gtlu_basis");

    const auto dir = gtopt::test::unique_test_dir("basis_lu_mip");
    std::filesystem::create_directories(dir);
    const auto file = std::filesystem::path {dir} / "highs.opts";
    {
      std::ofstream out(file);
      out << k_lu_option << " = gtlu_basis\n";
    }
    opts.basis_lu.reset();
    opts.param_file = file.string();
    backend->apply_options(opts);
    backend->initial_solve();
    CHECK(lu_of(*backend) == "gtlu_basis");
    std::filesystem::remove_all(dir);
  }

  SUBCASE("a fallback attempt of auto runs the LU of HiGHS")
  {
    backend->add_col(0.0, 1.5, -1.0);
    for (const auto lu : {BasisLu::automatic, BasisLu::gtlu}) {
      opts.basis_lu = lu;
      opts.fallback_attempt = 0;
      backend->apply_options(opts);
      backend->resolve();
      CHECK(lu_of(*backend) == "gtlu_basis");

      opts.fallback_attempt = 1;
      backend->apply_options(opts);
      backend->resolve();
      CHECK(lu_of(*backend)
            == (lu == BasisLu::automatic ? "highs" : "gtlu_basis"));
      CHECK(backend->obj_value() == doctest::Approx(-1.5));
    }
    // the next first attempt is gtopt-lu again
    opts.basis_lu.reset();
    opts.fallback_attempt = 0;
    backend->apply_options(opts);
    backend->resolve();
    CHECK(lu_of(*backend) == "gtlu_basis");
  }

  SUBCASE("a robust retry of auto runs the LU of HiGHS")
  {
    backend->apply_options(opts);
    backend->add_col(0.0, 1.5, -1.0);
    backend->initial_solve();
    CHECK(lu_of(*backend) == "gtlu_basis");

    backend->engage_robust_solve();
    backend->apply_options(opts);  // the fallback cycle applies them again
    backend->resolve();
    CHECK(lu_of(*backend) == "highs");
    CHECK(backend->obj_value() == doctest::Approx(-1.5));

    backend->disengage_robust_solve();
    backend->resolve();
    CHECK(lu_of(*backend) == "gtlu_basis");

    // an explicit value stays
    opts.basis_lu = BasisLu::gtlu;
    backend->apply_options(opts);
    backend->engage_robust_solve();
    backend->resolve();
    CHECK(lu_of(*backend) == "gtlu_basis");
    backend->disengage_robust_solve();
  }

  SUBCASE("a clone keeps it")
  {
    opts.basis_lu = BasisLu::native;
    backend->apply_options(opts);
    const auto copy = backend->clone();
    REQUIRE(copy != nullptr);
    CHECK(lu_of(*copy) == "highs");
  }

  SUBCASE("the options file wins over auto, an explicit value over the file")
  {
    const auto dir = gtopt::test::unique_test_dir("basis_lu");
    std::filesystem::create_directories(dir);
    const auto file = std::filesystem::path {dir} / "highs.opts";
    {
      std::ofstream out(file);
      out << k_lu_option << " = highs\n";
    }
    opts.param_file = file.string();
    backend->apply_options(opts);
    CHECK(lu_of(*backend) == "highs");
    opts.basis_lu = BasisLu::gtlu;
    backend->apply_options(opts);
    CHECK(lu_of(*backend) == "gtlu_basis");
    std::filesystem::remove_all(dir);
  }
}

// HiGHS dse.7 with gtopt-lu ended this synthetic MIP as optimal at -724.96:
// a strong branching solve went on with the LU of another basis.
TEST_CASE("basis_lu: a MIP has the same optimum with both LUs")  // NOLINT
{
  if (!make_gtlu_backend()) {
    return;
  }
  const auto model = read_mps(std::filesystem::path {GTOPT_TEST_FIXTURES_DIR}
                              / "basis_lu" / "strong_branching_mip.mps");
  REQUIRE(model.has_value());
  REQUIRE(model->is_mip());
  for (const auto lu : {BasisLu::automatic, BasisLu::native, BasisLu::gtlu}) {
    for (const bool presolve : {true, false}) {
      CAPTURE(static_cast<int>(lu));
      CAPTURE(presolve);
      const auto result = solve_mps(*model,
                                    "highs",
                                    SolverOptions {
                                        .threads = 1,
                                        .presolve = presolve,
                                        .mip_gap = 0.0,
                                        .basis_lu = lu,
                                    });
      REQUIRE(result.has_value());
      CHECK(result->status == "optimal");
      CHECK(result->objective.value_or(0.0)
            == doctest::Approx(-941.345173513).epsilon(1e-6));
    }
  }
}
