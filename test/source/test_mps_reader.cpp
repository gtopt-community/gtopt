/**
 * @file      test_mps_reader.cpp
 * @brief     Unit tests of the MPS reader and `gtopt --solve-mps`
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/exit_code.hpp>
#include <gtopt/gtopt_cli.hpp>
#include <gtopt/mps_reader.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/sparse_col.hpp>
#include <zlib.h>
#include <zstd.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

// Every section and bound type the reader supports.
constexpr std::string_view k_full_mps = R"(* a comment line
NAME          TINY
ROWS
 N  COST
 L  LIM1
 G  LIM2
 E  MYEQN
 N  FREE
COLUMNS
    X1        COST         1.0   LIM1         1.0
    X1        LIM2         1.0
    MARKER                 'MARKER'                 'INTORG'
    X2        COST         2.0   LIM1         1.0
    X2        MYEQN       -1.0   FREE         5.0
    MARKER                 'MARKER'                 'INTEND'
    X3        COST        -1.0   MYEQN        1.0
    X4        COST        +3.5   LIM2         2.0
    X5        COST         0.0   LIM2         1.0
    X6        COST         0.0   LIM2         1.0
RHS
    RHS       COST        -10.0
    RHS       LIM1         4.0   LIM2         1.0
    RHS       MYEQN        7.0   FREE         9.0
RANGES
    RNG       LIM1         2.5   MYEQN       -3.0
BOUNDS
 UP BND       X1           4.0
 MI BND       X2
 UP BND       X2           1.0
 UP BND       X3          -2.0
 FX BND       X4           1.25
 BV BND       X5
 LI BND       X6           2
 UI BND       X6           1e+30
ENDATA
)";

// min x + 2y + 5  s.t.  x + y >= 2,  0 <= x <= 1.5,  y >= 0
// LP optimum x = 1.5, y = 0.5: 7.5.  With y integer: x = 1, y = 1: 8.
constexpr std::string_view k_lp_mps = R"(NAME SOLVE
ROWS
 N COST
 G C1
COLUMNS
 X COST 1 C1 1
 Y COST 2 C1 1
RHS
 RHS COST -5 C1 2
BOUNDS
 UP BND X 1.5
ENDATA
)";

constexpr std::string_view k_mip_mps = R"(NAME SOLVE
ROWS
 N COST
 G C1
COLUMNS
 X COST 1 C1 1
 M 'MARKER' 'INTORG'
 Y COST 2 C1 1
 M 'MARKER' 'INTEND'
RHS
 RHS COST -5 C1 2
BOUNDS
 UP BND X 1.5
ENDATA
)";

// max -x - 2y - 5 over the LP above: -7.5.
constexpr std::string_view k_max_mps = R"(NAME SOLVE
OBJSENSE
    MAX
ROWS
 N COST
 G C1
COLUMNS
 X COST -1 C1 1
 Y COST -2 C1 1
RHS
 RHS COST 5 C1 2
BOUNDS
 UP BND X 1.5
ENDATA
)";

// x + y >= 2 with x, y <= 0.5.
constexpr std::string_view k_infeasible_mps = R"(NAME INF
ROWS
 N COST
 G C1
COLUMNS
 X COST 1 C1 1
 Y COST 1 C1 1
RHS
 C1 2
BOUNDS
 UP X 0.5
 UP Y 0.5
ENDATA
)";

[[nodiscard]] MpsModel parse_ok(std::string_view text)
{
  auto model = parse_mps(text);
  REQUIRE_MESSAGE(model.has_value(), model.error_or(""));
  return std::move(*model);
}

[[nodiscard]] std::string parse_error(std::string_view text)
{
  const auto model = parse_mps(text);
  REQUIRE_FALSE(model.has_value());
  return model.error_or("");
}

/// The default solver, or "" when no plugin is available.
[[nodiscard]] std::string any_solver()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  try {
    return std::string {reg.default_solver()};
  } catch (const std::exception&) {
    return {};
  }
}

/// The default solver when it solves MIPs, else the first MIP solver.
[[nodiscard]] std::string any_mip_solver()
{
  auto& reg = SolverRegistry::instance();
  auto def = any_solver();
  if (!def.empty() && reg.supports_mip(def)) {
    return def;
  }
  for (const auto& name : reg.available_solvers()) {
    if (reg.supports_mip(name)) {
      return name;
    }
  }
  return {};
}

[[nodiscard]] std::filesystem::path write_text(const std::filesystem::path& p,
                                               std::string_view text)
{
  std::ofstream(p, std::ios::binary) << text;
  return p;
}

}  // namespace

TEST_CASE("parse_mps: every supported section and bound type")  // NOLINT
{
  const auto m = parse_ok(k_full_mps);
  constexpr double inf = DblMax;
  CHECK(m.name == "TINY");
  CHECK_FALSE(m.maximize);
  CHECK(m.obj_constant == doctest::Approx(10.0));

  SUBCASE("rows: free rows dropped, ranges applied")
  {
    REQUIRE(m.nrows() == 3);
    CHECK(m.row_names == std::vector<std::string> {"LIM1", "LIM2", "MYEQN"});
    // L, rhs 4, range 2.5 -> [1.5, 4]
    CHECK(m.row_lb[0] == doctest::Approx(1.5));
    CHECK(m.row_ub[0] == doctest::Approx(4.0));
    // G, rhs 1 -> [1, inf)
    CHECK(m.row_lb[1] == doctest::Approx(1.0));
    CHECK(m.row_ub[1] == inf);
    // E, rhs 7, range -3 -> [4, 7]
    CHECK(m.row_lb[2] == doctest::Approx(4.0));
    CHECK(m.row_ub[2] == doctest::Approx(7.0));
  }

  SUBCASE("columns, objective and bounds")
  {
    REQUIRE(m.ncols() == 6);
    CHECK(m.obj == std::vector<double> {1.0, 2.0, -1.0, 3.5, 0.0, 0.0});
    CHECK(m.col_lb[0] == 0.0);  // UP 4
    CHECK(m.col_ub[0] == doctest::Approx(4.0));
    CHECK(m.col_lb[1] == -inf);  // MI then UP 1
    CHECK(m.col_ub[1] == doctest::Approx(1.0));
    CHECK(m.col_lb[2] == -inf);  // negative UP on a default lower bound
    CHECK(m.col_ub[2] == doctest::Approx(-2.0));
    CHECK(m.col_lb[3] == doctest::Approx(1.25));  // FX
    CHECK(m.col_ub[3] == doctest::Approx(1.25));
    CHECK(m.col_lb[4] == 0.0);  // BV
    CHECK(m.col_ub[4] == 1.0);
    CHECK(m.col_lb[5] == doctest::Approx(2.0));  // LI 2, UI 1e30 = inf
    CHECK(m.col_ub[5] == inf);
  }

  SUBCASE("integer columns: markers and BV / LI / UI")
  {
    CHECK(m.int_cols == std::vector<std::int32_t> {1, 4, 5});
    CHECK(m.is_mip());
  }

  SUBCASE("compressed sparse columns")
  {
    CHECK(m.matbeg == std::vector<std::int32_t> {0, 2, 4, 5, 6, 7, 8});
    CHECK(m.matind == std::vector<std::int32_t> {0, 1, 0, 2, 2, 1, 1, 1});
    CHECK(m.matval
          == std::vector<double> {1.0, 1.0, 1.0, -1.0, 1.0, 2.0, 1.0, 1.0});
  }
}

TEST_CASE("parse_mps: dialect details")  // NOLINT
{
  SUBCASE("OBJSENSE inline and on the next line")
  {
    CHECK(parse_ok(k_max_mps).maximize);
    const auto m = parse_ok(
        "NAME X\nOBJSENSE MAXIMIZE\nROWS\n N C\nCOLUMNS\n X C 1\nENDATA\n");
    CHECK(m.maximize);
    CHECK_FALSE(
        parse_ok("OBJSENSE\n MIN\nROWS\n N C\nCOLUMNS\n X C 1\nENDATA\n")
            .maximize);
  }

  SUBCASE("OBJNAME picks the objective among several N rows")
  {
    const auto m = parse_ok(
        "OBJNAME\n B\nROWS\n N A\n N B\n L R\nCOLUMNS\n X A 7 B 3\n X R 1\n"
        "RHS\n A 100 B -2\nENDATA\n");
    CHECK(m.obj == std::vector<double> {3.0});
    CHECK(m.obj_constant == doctest::Approx(2.0));
    CHECK(m.nrows() == 1);
  }

  SUBCASE("RHS and RANGES without a set name")
  {
    const auto m = parse_ok(
        "ROWS\n N C\n L R\nCOLUMNS\n X C 1 R 1\nRHS\n R 3\nRANGES\n R 1\n"
        "ENDATA\n");
    CHECK(m.row_lb[0] == doctest::Approx(2.0));
    CHECK(m.row_ub[0] == doctest::Approx(3.0));
  }

  SUBCASE("G and E rows with positive ranges")
  {
    const auto m = parse_ok(
        "ROWS\n N C\n G G1\n E E1\nCOLUMNS\n X C 1 G1 1\n X E1 1\n"
        "RHS\n RHS G1 1 E1 5\nRANGES\n RNG G1 2 E1 1\nENDATA\n");
    CHECK(m.row_lb == std::vector<double> {1.0, 5.0});
    CHECK(m.row_ub == std::vector<double> {3.0, 6.0});
  }

  SUBCASE("PL, FR and tabs; CRLF line ends; no trailing newline")
  {
    const auto m = parse_ok(
        "ROWS\r\n N C\r\nCOLUMNS\r\n\tX\tC\t1\r\n Y C 1\r\nBOUNDS\r\n"
        " UP B X 3\r\n PL B X\r\n FR B Y\r\nENDATA");
    CHECK(m.col_ub[0] == DblMax);
    CHECK(m.col_lb[1] == -DblMax);
    CHECK(m.col_ub[1] == DblMax);
  }

  SUBCASE("a column split over non-adjacent lines")
  {
    const auto m = parse_ok(
        "ROWS\n N C\n L A\n L B\nCOLUMNS\n X A 1\n Y A 2\n X B 3\nENDATA\n");
    CHECK(m.matbeg == std::vector<std::int32_t> {0, 2, 3});
    CHECK(m.matind == std::vector<std::int32_t> {0, 1, 0});
    CHECK(m.matval == std::vector<double> {1.0, 3.0, 2.0});
  }

  SUBCASE("UP below zero keeps an explicit lower bound")
  {
    const auto m = parse_ok(
        "ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n LO B X -5\n UP B X -1\n"
        "ENDATA\n");
    CHECK(m.col_lb[0] == doctest::Approx(-5.0));
    CHECK(m.col_ub[0] == doctest::Approx(-1.0));
  }

  SUBCASE("huge literals are infinite")
  {
    const auto m = parse_ok(
        "ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n LO B X -1e400\n UP B X 1e31\n"
        "ENDATA\n");
    CHECK(m.col_lb[0] == -DblMax);
    CHECK(m.col_ub[0] == DblMax);
  }

  SUBCASE("out-of-range literals: too small is zero, too large infinite")
  {
    // from_chars reports both with the same error; 1e-400 was read as
    // infinity.  The upper bound of X is the literal under test.
    const auto upper = [](std::string_view literal)
    {
      const auto m = parse_ok(
          std::format("ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n LO B X -9\n"
                      " UP B X {}\nENDATA\n",
                      literal));
      return m.col_ub[0];
    };
    const std::string zeros(400, '0');
    for (const auto& tiny : {std::string {"1e-400"},
                             std::string {"-1E-400"},
                             std::string {"+1.5e-0400"},
                             std::string {"123.4e-500"},
                             std::string {"1e-99999999999999999999"},
                             "0." + zeros + "1",
                             // 10^400 * 10^-800 = 1e-400
                             "1" + zeros + "e-800"})
    {
      CAPTURE(tiny);
      CHECK(upper(tiny) == doctest::Approx(0.0));
    }
    for (const auto& huge : {std::string {"1e400"},
                             std::string {"1.5E+400"},
                             std::string {"1e99999999999999999999"},
                             "1" + zeros,
                             // 1e-401 * 1e800 = 1e399
                             "0." + zeros + "1e800"})
    {
      CAPTURE(huge);
      CHECK(upper(huge) == DblMax);
    }
  }
}

TEST_CASE("parse_mps: errors name the line")  // NOLINT
{
  CHECK(parse_error("ROWS\n N C\nQUADOBJ\n X X 1\nENDATA\n")
            .contains("unsupported MPS section 'QUADOBJ'"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C 1\nSOS\nENDATA\n")
            .contains("'SOS'"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X D 1\nENDATA\n")
            .contains("line 4: unknown row 'D'"));
  CHECK(parse_error("ROWS\n N C\n L R\nCOLUMNS\n X R 1 R 2\nENDATA\n")
            .contains("duplicate entry for column 'X', row 'R'"));
  CHECK(parse_error("ROWS\n N C\n L C\nENDATA\n").contains("duplicate row"));
  CHECK(
      parse_error("ROWS\n N C\nCOLUMNS\n X C 1\n").contains("missing ENDATA"));
  CHECK(parse_error("COLUMNS\nENDATA\n").contains("no ROWS section"));
  CHECK(parse_error("ROWS\n L R\nENDATA\n").contains("no objective"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C abc\nENDATA\n")
            .contains("bad number 'abc'"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n SC B X 1\nENDATA\n")
            .contains("unsupported bound type 'SC'"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n UP B Z 1\nENDATA\n")
            .contains("unknown column 'Z'"));
  CHECK(parse_error("ROWS\n X C\nENDATA\n").contains("unknown row type 'X'"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C\nENDATA\n")
            .contains("COLUMNS line"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n M 'MARKER' 'SOSORG'\nENDATA\n")
            .contains("unknown MARKER"));
  CHECK(parse_error("OBJSENSE\n SIDEWAYS\nROWS\n N C\nENDATA\n")
            .contains("unknown OBJSENSE"));
  CHECK(parse_error(" X C 1\nROWS\n N C\nENDATA\n")
            .contains("data line outside a section"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C 1\nRANGES\n R C 1\nENDATA\n")
            .contains("RANGES entry on the objective row"));
}

TEST_CASE("read_mps_text: plain, gzip and zstd files")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("mps_reader");
  const std::string text {k_lp_mps};

  SUBCASE("plain")
  {
    const auto got = read_mps_text(write_text(dir / "a.mps", text));
    CHECK(got.value_or("") == text);
  }

  SUBCASE("gzip")
  {
    const auto path = dir / "a.mps.gz";
    gzFile f = gzopen(path.c_str(), "wb");
    REQUIRE(f != nullptr);
    CHECK(gzwrite(f, text.data(), static_cast<unsigned>(text.size()))
          == static_cast<int>(text.size()));
    gzclose(f);
    CHECK(read_mps_text(path).value_or("") == text);
    // read_mps parses through the same path
    const auto m = read_mps(path);
    CHECK((m && m->ncols() == 2));
  }

  SUBCASE("zstd")
  {
    std::string packed(ZSTD_compressBound(text.size()), '\0');
    const auto n = ZSTD_compress(
        packed.data(), packed.size(), text.data(), text.size(), 3);
    REQUIRE(ZSTD_isError(n) == 0U);
    packed.resize(n);
    const auto path = write_text(dir / "a.mps.zst", packed);
    CHECK(read_mps_text(path).value_or("") == text);

    // A truncated frame is an error, not a short text.
    packed.resize(n / 2);
    const auto cut = write_text(dir / "cut.mps.zst", packed);
    CHECK_FALSE(read_mps_text(cut).has_value());
  }

  SUBCASE("refused and missing files")
  {
    const auto xz = read_mps_text(write_text(dir / "a.mps.xz", "x"));
    REQUIRE_FALSE(xz.has_value());
    CHECK(xz.error().contains(".xz is not supported"));
    CHECK_FALSE(read_mps_text(dir / "missing.mps").has_value());
    CHECK_FALSE(read_mps_text(dir / "missing.mps.gz").has_value());
    CHECK_FALSE(read_mps_text(dir / "missing.mps.zst").has_value());
    const auto bad = read_mps(write_text(dir / "bad.mps", "ROWS\n Q C\n"));
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().contains("bad.mps: line 2"));
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE("mps_to_flat: minimisation and solver infinity")  // NOLINT
{
  constexpr double solver_inf = 1e30;
  const auto flat = mps_to_flat(parse_ok(k_max_mps), solver_inf);
  CHECK(flat.ncols == 2);
  CHECK(flat.nrows == 1);
  // max -x - 2y - 5  ->  min x + 2y + 5
  CHECK(flat.objval == std::vector<double> {1.0, 2.0});
  CHECK(flat.obj_constant_raw == doctest::Approx(5.0));
  CHECK(flat.colub == std::vector<double> {1.5, solver_inf});
  CHECK(flat.rowub == std::vector<double> {solver_inf});
  CHECK(flat.collb == std::vector<double> {0.0, 0.0});
  CHECK(flat.col_scales == std::vector<double> {1.0, 1.0});
  CHECK(flat.colnm == std::vector<std::string> {"X", "Y"});
  CHECK(flat.name == "SOLVE");

  const auto full = mps_to_flat(parse_ok(k_full_mps), solver_inf);
  CHECK(full.collb[1] == -solver_inf);
  CHECK(full.colint == std::vector<std::int32_t> {1, 4, 5});
}

TEST_CASE("solve_mps: LP, MIP, maximisation, infeasible")  // NOLINT
{
  const auto solver = any_solver();
  if (solver.empty()) {
    MESSAGE("no solver plugin: skipping");
    return;
  }
  CAPTURE(solver);

  SUBCASE("LP with an objective constant")
  {
    const auto r = solve_mps(parse_ok(k_lp_mps), solver, {});
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(r->status == "optimal");
    CHECK(r->raw_status == 0);
    CHECK(r->objective.value_or(0.0) == doctest::Approx(7.5));
    CHECK(r->solver.starts_with(solver + "/"));
  }

  SUBCASE("maximisation reports the MPS sense")
  {
    const auto r = solve_mps(parse_ok(k_max_mps), solver, {});
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(r->objective.value_or(0.0) == doctest::Approx(-7.5));
  }

  SUBCASE("infeasible")
  {
    const auto r = solve_mps(parse_ok(k_infeasible_mps), solver, {});
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(r->status != "optimal");
    CHECK_FALSE(r->objective.has_value());
  }

  SUBCASE("MIP")
  {
    const auto mip = any_mip_solver();
    if (mip.empty()) {
      return;
    }
    const auto r = solve_mps(parse_ok(k_mip_mps), mip, {});
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(r->status == "optimal");
    CHECK(r->objective.value_or(0.0) == doctest::Approx(8.0));
  }

  SUBCASE("unknown solver and MIP on an LP-only solver are errors")
  {
    CHECK_FALSE(
        solve_mps(parse_ok(k_lp_mps), "no_such_solver", {}).has_value());
    if (SolverRegistry::instance().has_solver("clp")) {
      const auto r = solve_mps(parse_ok(k_mip_mps), "clp", {});
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains("LP-only"));
    }
  }
}

TEST_CASE("run_solve_mps_command: output and exit codes")  // NOLINT
{
  const auto solver = any_solver();
  if (solver.empty()) {
    MESSAGE("no solver plugin: skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("solve_mps_cli");
  const auto run = [&](const std::filesystem::path& file, std::string_view s)
  {
    std::ostringstream out;
    std::ostringstream err;
    const int code = run_solve_mps_command(file, s, {}, out, err);
    return std::tuple {code, out.str(), err.str()};
  };

  SUBCASE("optimal")
  {
    const auto [code, out, err] =
        run(write_text(dir / "lp.mps", k_lp_mps), solver);
    CHECK(code == exit_code::success);
    CHECK(out.contains("problem: SOLVE LP rows=1 cols=2 nnz=2 integers=0"));
    CHECK(out.contains("status: optimal"));
    CHECK(out.contains("objective: 7.5"));
  }

  SUBCASE("default solver")
  {
    const auto [code, out, err] = run(write_text(dir / "lp.mps", k_lp_mps), "");
    CHECK(code == exit_code::success);
    CHECK(out.contains("solver: "));
  }

  SUBCASE("not optimal")
  {
    const auto [code, out, err] =
        run(write_text(dir / "inf.mps", k_infeasible_mps), solver);
    CHECK(code == exit_code::non_optimal);
    CHECK_FALSE(out.contains("objective:"));
  }

  SUBCASE("input errors")
  {
    const auto [code, out, err] = run(dir / "missing.mps", solver);
    CHECK(code == exit_code::input_error);
    CHECK(err.contains("cannot open"));
    const auto [code2, out2, err2] =
        run(write_text(dir / "lp.mps", k_lp_mps), "no_such_solver");
    CHECK(code2 == exit_code::usage);
    CHECK(err2.contains("not available"));
  }

  SUBCASE("a MIP on an LP-only solver is a usage error, before any solve")
  {
    if (!SolverRegistry::instance().has_solver("clp")) {
      return;
    }
    const auto [code, out, err] =
        run(write_text(dir / "mip.mps", k_mip_mps), "clp");
    CHECK(code == exit_code::usage);
    CHECK(err.contains("LP-only"));
    CHECK_FALSE(out.contains("status:"));
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE("gtopt_cli_main --solve-mps")  // NOLINT
{
  const auto solver = any_solver();
  if (solver.empty()) {
    MESSAGE("no solver plugin: skipping");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("solve_mps_main");
  const auto file = write_text(dir / "lp.mps", k_lp_mps);
  std::ostringstream out;
  std::ostringstream err;
  const int code = gtopt_cli_main(
      {"--solve-mps", file.string(), "--solver", solver, "--threads", "1"},
      out,
      err,
      /*stdout_is_tty=*/false);
  CHECK(code == exit_code::success);
  CHECK(out.str().contains("objective: 7.5"));

  std::ostringstream out2;
  std::ostringstream err2;
  CHECK(gtopt_cli_main({"--solve-mps", file.string(), "--algorithm", "nope"},
                       out2,
                       err2,
                       /*stdout_is_tty=*/false)
        == exit_code::usage);
  gtopt::test::remove_test_path(dir);
}

TEST_CASE(  // NOLINT
    "[regression] --solve-mps and --dump-case honour --sandbox-root")
{
  // #1214 H9: both one-shot commands ran before the sandbox was
  // installed, so a file outside --sandbox-root was read.
  if constexpr (gtopt::platform::is_windows) {
    return;  // the path sandbox is POSIX-only
  }
  struct ClearSandbox
  {
    ClearSandbox() = default;
    ClearSandbox(const ClearSandbox&) = delete;
    ClearSandbox& operator=(const ClearSandbox&) = delete;
    ClearSandbox(ClearSandbox&&) = delete;
    ClearSandbox& operator=(ClearSandbox&&) = delete;
    ~ClearSandbox() { clear_path_sandbox(); }
  };
  const ClearSandbox guard;
  const auto dir = gtopt::test::unique_test_dir("solve_mps_sandbox");
  const auto root = dir / "tenant";
  std::filesystem::create_directories(root);
  const auto outside_json =
      write_text(dir / "outside.json", R"({"system": {"name": "x"}})");

  SUBCASE("--dump-case of a file outside the root is refused")
  {
    std::ostringstream out;
    std::ostringstream err;
    const int code = gtopt_cli_main(
        {"--sandbox-root", root.string(), "--dump-case", outside_json.string()},
        out,
        err,
        /*stdout_is_tty=*/false);
    CHECK(code == exit_code::input_error);
    CHECK_FALSE(out.str().contains("\"merged\""));
  }

  SUBCASE("--solve-mps of a file outside the root is refused")
  {
    const auto mps = write_text(dir / "outside.mps", k_lp_mps);
    std::ostringstream out;
    std::ostringstream err;
    const int code = gtopt_cli_main(
        {"--sandbox-root", root.string(), "--solve-mps", mps.string()},
        out,
        err,
        /*stdout_is_tty=*/false);
    // A solver-less host stops at "no solver" (usage, also 2) before the
    // read; with a solver the read itself must be refused.
    CHECK(code == exit_code::input_error);
    CHECK_FALSE(out.str().contains("objective"));
    if (!any_solver().empty()) {
      CHECK(err.str().contains("sandbox"));
    }
  }

  gtopt::test::remove_test_path(dir);
}

TEST_CASE("mps_reported_objective: optimum or stopped incumbent")  // NOLINT
{
  // Optimal: the value, back in the MPS sense.
  CHECK(mps_reported_objective(true, false, 7.5, false).value_or(0.0)
        == doctest::Approx(7.5));
  CHECK(mps_reported_objective(true, false, 7.5, true).value_or(0.0)
        == doctest::Approx(-7.5));
  // A MIP stopped at a limit with a feasible incumbent reports it.
  CHECK(mps_reported_objective(false, true, 9.0, false).value_or(0.0)
        == doctest::Approx(9.0));
  CHECK(mps_reported_objective(false, true, 9.0, true).value_or(0.0)
        == doctest::Approx(-9.0));
  // No feasible point: nothing to report.
  CHECK_FALSE(mps_reported_objective(false, false, 9.0, false).has_value());
}

TEST_CASE("parse_mps: header aliases, -1e30 and blank data lines")  // NOLINT
{
  SUBCASE("OBJSENCE (misspelt) opens the objective-sense section")
  {
    const auto m = parse_ok(
        "NAME X\nOBJSENCE\n    MAX\nROWS\n N C\nCOLUMNS\n X C 1\nENDATA\n");
    CHECK(m.maximize);
  }

  SUBCASE("OBJNAME with the row on the header line")
  {
    const auto m = parse_ok(
        "OBJNAME B\nROWS\n N A\n N B\n L R\nCOLUMNS\n X A 7 B 3\n X R 1\n"
        "RHS\n A 100 B -2\nENDATA\n");
    CHECK(m.obj == std::vector<double> {3.0});
    CHECK(m.obj_constant == doctest::Approx(2.0));
    CHECK(m.nrows() == 1);
  }

  SUBCASE("-1e30 is minus infinity")
  {
    const auto m = parse_ok(
        "ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n LO B X -1e30\n UP B X 5\n"
        "ENDATA\n");
    CHECK(m.col_lb[0] == -DblMax);
    CHECK(m.col_ub[0] == doctest::Approx(5.0));
  }

  SUBCASE("a data line of blanks is skipped")
  {
    const auto m = parse_ok("ROWS\n N C\nCOLUMNS\n   \t \n X C 1\nENDATA\n");
    CHECK(m.ncols() == 1);
    CHECK(m.obj == std::vector<double> {1.0});
  }
}

TEST_CASE("parse_mps: short ROWS / RHS / BOUNDS lines are errors")  // NOLINT
{
  CHECK(parse_error("ROWS\n N\nENDATA\n")
            .contains("ROWS line needs a type and a name"));
  CHECK(parse_error("ROWS\n N C\n L R\nCOLUMNS\n X R 1\nRHS\n RHS\nENDATA\n")
            .contains("RHS/RANGES line needs a row and a value"));
  CHECK(
      parse_error("ROWS\n N C\n L R\nCOLUMNS\n X R 1\nRHS\n RHS Q 1\nENDATA\n")
          .contains("unknown row 'Q'"));
  CHECK(parse_error(
            "ROWS\n N C\n L R\nCOLUMNS\n X R 1\nRHS\n RHS R xyz\nENDATA\n")
            .contains("bad number 'xyz'"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n UP\nENDATA\n")
            .contains("BOUNDS line needs a type and a column"));
  CHECK(
      parse_error("ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n UP B X 1 2\nENDATA\n")
          .contains("bad BOUNDS line for type 'UP'"));
  CHECK(parse_error("ROWS\n N C\nCOLUMNS\n X C 1\nBOUNDS\n UP B X zz\nENDATA\n")
            .contains("bad number 'zz'"));
}

TEST_CASE("solve_mps: an unbounded LP reports no objective")  // NOLINT
{
  const auto solver = any_solver();
  if (solver.empty()) {
    MESSAGE("no solver plugin: skipping");
    return;
  }
  CAPTURE(solver);
  // min -x  s.t.  x >= 1, x >= 0: unbounded below.
  const auto r =
      solve_mps(parse_ok("NAME U\nROWS\n N C\n G R\nCOLUMNS\n X C -1 R 1\n"
                         "RHS\n RHS R 1\nENDATA\n"),
                solver,
                {});
  REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
  // "unbounded", or "not_optimal" / "infeasible" from a solver that
  // only proves "infeasible or unbounded" after presolve
  CHECK(r->status != "optimal");
  CHECK_FALSE(r->objective.has_value());
}
