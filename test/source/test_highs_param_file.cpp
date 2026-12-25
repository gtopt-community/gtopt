// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_highs_param_file.cpp
 * @brief     HiGHS options file applied to every solve (LP and MIP)
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Before, the HiGHS plugin read only `highs_warmstart.opts`, and only on
 * warm re-solves: a case could not set `simplex_lu_backend = gtlu_basis`,
 * `mip_root_max_separation_rounds` or any other HiGHS option without a
 * typed gtopt field.  Now `highs.opts` (sibling of `param_file`) or a
 * `highs*` `param_file` is applied to every solve; options the linked
 * HiGHS lacks are skipped with a warning (highs_param_file.hpp).
 */

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/highs_param_file.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_registry.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool hpf_have_highs()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver("highs");
}

/// min x + y  s.t.  x + y >= 1.5, x, y in [0, 10]; @p integer makes x and y
/// integer (MIP optimum 2, LP optimum 1.5).
void hpf_add_lp(LinearInterface& li, bool integer)
{
  const auto x = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
      .is_integer = integer,
  });
  const auto y = li.add_col(SparseCol {
      .uppb = 10.0,
      .cost = 1.0,
      .is_integer = integer,
  });
  SparseRow r;
  r[x] = 1.0;
  r[y] = 1.0;
  r.lowb = 1.5;
  r.uppb = LinearProblem::DblMax;
  std::ignore = li.add_row(r);
}

/// A scratch `solvers/` directory with `cplex.prm` and a HiGHS options
/// file (@p name) that sets a known option, a fork-only / unknown option,
/// a bad value and an option the typed fields also write.
struct HpfDir
{
  std::filesystem::path dir;

  explicit HpfDir(const std::string& tag, const std::string& name)
      : dir(gtopt::test::unique_test_dir(tag))
  {
    {
      std::ofstream f {dir / "cplex.prm"};
      f << "CPLEX Parameter File Version 22.1.1.0\n";
      f << "CPXPARAM_MIP_Cuts_Gomory 2\n";
    }
    std::ofstream h {dir / name};
    h << "# HiGHS options, applied to every solve\n";
    h << "mip_max_nodes = 77\n";
    h << "gtopt_no_such_option_for_this_test = 3\n";
    h << "mip_pool_soft_limit = not_a_number\n";
    // The typed `algorithm = dual` writes simplex_strategy = 1 and wins.
    h << "simplex_strategy = 4\n";
  }
  HpfDir(const HpfDir&) = delete;
  HpfDir& operator=(const HpfDir&) = delete;
  HpfDir(HpfDir&&) = delete;
  HpfDir& operator=(HpfDir&&) = delete;
  ~HpfDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

[[nodiscard]] SolverOptions hpf_options(std::optional<std::string> param_file)
{
  SolverOptions o;
  o.algorithm = LPAlgo::dual;
  o.threads = 1;
  o.param_file = std::move(param_file);
  return o;
}

}  // namespace

TEST_CASE("highs_options_file picks the HiGHS options file")  // NOLINT
{
  CHECK_FALSE(highs_options_file(std::nullopt).has_value());
  CHECK_FALSE(highs_options_file(std::string {}).has_value());
  // A non-HiGHS param_file: the highs.opts sibling.
  CHECK(highs_options_file(std::string {"case/solvers/cplex.prm"})
            .value_or(std::filesystem::path {})
        == std::filesystem::path {"case/solvers/highs.opts"});
  // A HiGHS param_file is the file itself (explicit or auto-discovered).
  CHECK(highs_options_file(std::string {"case/solvers/highs.opts"})
            .value_or(std::filesystem::path {})
        == std::filesystem::path {"case/solvers/highs.opts"});
  CHECK(highs_options_file(std::string {"case/solvers/highs.prm"})
            .value_or(std::filesystem::path {})
        == std::filesystem::path {"case/solvers/highs.prm"});
  // The warm-start sibling is never the every-solve file.
  CHECK(highs_options_file(std::string {"case/solvers/highs_warmstart.opts"})
            .value_or(std::filesystem::path {})
        == std::filesystem::path {"case/solvers/highs.opts"});
}

TEST_CASE("HiGHS options file reaches every LP and MIP solve")  // NOLINT
{
  if (!hpf_have_highs()) {
    return;
  }
  for (const bool sibling : {true, false}) {
    CAPTURE(sibling);
    const HpfDir d {sibling ? "hpf_sibling" : "hpf_direct",
                    sibling ? "highs.opts" : "highs.prm"};
    const auto param_file =
        (d.dir / (sibling ? "cplex.prm" : "highs.prm")).string();

    {
      LinearInterface li("highs");
      hpf_add_lp(li, /*integer=*/false);
      REQUIRE(li.initial_solve(hpf_options(param_file)).has_value());
      REQUIRE(li.is_optimal());
      CHECK(li.get_obj_value() == doctest::Approx(1.5));
      CHECK(li.solver_int_param("mip_max_nodes").value_or(-1) == 77);
      // Typed fields win over the file.
      CHECK(li.solver_int_param("simplex_strategy").value_or(-1) == 1);
      // A cold re-solve applies it again.
      REQUIRE(li.resolve(hpf_options(param_file)).has_value());
      CHECK(li.solver_int_param("mip_max_nodes").value_or(-1) == 77);
    }
    {
      LinearInterface li("highs");
      hpf_add_lp(li, /*integer=*/true);
      REQUIRE(li.initial_solve(hpf_options(param_file)).has_value());
      REQUIRE(li.is_optimal());
      CHECK(li.get_obj_value() == doctest::Approx(2.0));
      CHECK(li.solver_int_param("mip_max_nodes").value_or(-1) == 77);
    }
  }
}

TEST_CASE("HiGHS without an options file keeps its defaults")  // NOLINT
{
  if (!hpf_have_highs()) {
    return;
  }
  SUBCASE("no param_file")
  {
    LinearInterface li("highs");
    hpf_add_lp(li, /*integer=*/false);
    REQUIRE(li.initial_solve(hpf_options(std::nullopt)).has_value());
    CHECK(li.is_optimal());
    CHECK(li.solver_int_param("mip_max_nodes").value_or(77) != 77);
  }
  SUBCASE("param_file without a highs.opts sibling")
  {
    const auto dir = gtopt::test::unique_test_dir("hpf_none");
    {
      std::ofstream f {dir / "cplex.prm"};
      f << "CPXPARAM_MIP_Cuts_Gomory 2\n";
    }
    LinearInterface li("highs");
    hpf_add_lp(li, /*integer=*/false);
    REQUIRE(li.initial_solve(hpf_options((dir / "cplex.prm").string()))
                .has_value());
    CHECK(li.is_optimal());
    CHECK(li.solver_int_param("mip_max_nodes").value_or(77) != 77);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
}
