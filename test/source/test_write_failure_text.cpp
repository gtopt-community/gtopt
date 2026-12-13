// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_write_failure_text.cpp
 * @brief: in-memory writers (basis, MIP-start dump, LP
 *            fingerprint) never leave a truncated file
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <string>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/basis.hpp>
#include <gtopt/basis_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/solver_options.hpp>

#include "fault_injection.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;
namespace afd = gtopt::atomic_file_detail;

ssize_t txtw_write_enospc(int /*fd*/, const void* /*b*/, std::size_t /*n*/)
{
  errno = ENOSPC;
  return -1;
}

int txtw_close_edquot(int fd)
{
  // the descriptor must still be released (seam contract)
  std::ignore = ::close(fd);
  errno = EDQUOT;
  return -1;
}

struct TxtwSeamGuard
{
  afd::Seams saved;
  explicit TxtwSeamGuard(const afd::Seams& s)
      : saved(afd::set_seams(s))
  {
  }
  TxtwSeamGuard(const TxtwSeamGuard&) = delete;
  TxtwSeamGuard& operator=(const TxtwSeamGuard&) = delete;
  TxtwSeamGuard(TxtwSeamGuard&&) = delete;
  TxtwSeamGuard& operator=(TxtwSeamGuard&&) = delete;
  ~TxtwSeamGuard() { std::ignore = afd::set_seams(saved); }
};

}  // namespace

TEST_CASE("save_basis: ENOSPC / EDQUOT at close keep the old basis")  // NOLINT
{
  const auto dir = test::unique_test_dir("txtw_basis");
  const auto f = dir / "cell.basis";
  Basis basis;
  basis.col_status = {BasisStatus::basic, BasisStatus::at_lower};
  basis.row_status = {BasisStatus::basic};
  REQUIRE(save_basis(f, basis));
  const auto before = test::fi_slurp(f);

  Basis bigger = basis;
  bigger.col_status.resize(1000, BasisStatus::at_upper);
  {
    const TxtwSeamGuard seam {afd::Seams {.write_fn = txtw_write_enospc}};
    const auto r = save_basis(f, bigger);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("cell.basis"));
    CHECK(r.error().message.contains("ENOSPC"));
  }
  {
    const TxtwSeamGuard seam {afd::Seams {.close_fn = txtw_close_edquot}};
    CHECK_FALSE(save_basis(f, bigger).has_value());
  }
  CHECK(test::fi_slurp(f) == before);
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  // the kept basis still loads
  CHECK(load_basis(f).has_value());
  fs::remove_all(dir);
}

TEST_CASE("dump_integer_solution: ENOSPC keeps the previous dump")  // NOLINT
{
  const auto dir = test::unique_test_dir("txtw_mipstart");
  const auto f = dir / "solution.start";
  LinearInterface li;
  const auto x = li.add_col(SparseCol {.lowb = 0.0, .uppb = 4.0, .cost = 1.0});
  const auto r = li.add_row(SparseRow {.lowb = 2.0, .uppb = SparseRow::DblMax});
  li.set_coeff(r, x, 1.0);
  REQUIRE(li.initial_solve(SolverOptions {.log_level = 0}).has_value());
  REQUIRE(dump_integer_solution(li, f.string()));
  const auto before = test::fi_slurp(f);
  REQUIRE(before.contains("ncols 1"));
  {
    const TxtwSeamGuard seam {afd::Seams {.write_fn = txtw_write_enospc}};
    const auto d = dump_integer_solution(li, f.string());
    REQUIRE_FALSE(d.has_value());
    CHECK(d.error().message.contains("solution.start"));
  }
  CHECK(test::fi_slurp(f) == before);
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  fs::remove_all(dir);
}

TEST_CASE(
    "write_lp_fingerprint: a failure is recorded, never thrown")  // NOLINT
{
  const auto dir = test::unique_test_dir("txtw_fingerprint");
  LpFingerprint fp;
  fp.col_hash = "c";
  fp.row_hash = "r";
  fp.structural_hash = "s";

  // the directory is created by the atomic writer (it threw before)
  const auto f = dir / "sub" / "lp_fingerprint_s1_p1.json";
  write_lp_fingerprint(fp, f.string(), 1, 1);
  REQUIRE(fs::exists(f));
  const auto before = test::fi_slurp(f);

  reset_output_write_failures();
  {
    const TxtwSeamGuard seam {afd::Seams {.write_fn = txtw_write_enospc}};
    fp.structural_hash = "changed";
    write_lp_fingerprint(fp, f.string(), 1, 1);
  }
  CHECK(output_write_failure_count() == 1);
  CHECK(test::fi_slurp(f) == before);
  CHECK(test::fi_tmp_leftovers(dir) == 0);
  reset_output_write_failures();
  fs::remove_all(dir);
}
