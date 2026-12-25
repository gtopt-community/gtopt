// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/sparse_lu_dump.hpp>

#include "log_capture.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
using namespace gtopt::sparse_lu;

namespace
{

Pattern small_pattern()
{
  // [[4, 0, 1], [0, 3, 0], [2, 0, 5]] in CSC
  return Pattern {
      .n = 3,
      .col_ptr = {0, 2, 3, 5},
      .row_idx = {0, 2, 1, 0, 2},
  };
}

std::string read_file(const std::filesystem::path& p)
{
  std::ifstream is(p);
  std::stringstream ss;
  ss << is.rdbuf();
  return ss.str();
}

/// Restores the dump configuration of the process (off) on exit.
struct DumpOff
{
  DumpOff() = default;
  DumpOff(const DumpOff&) = delete;
  DumpOff& operator=(const DumpOff&) = delete;
  DumpOff(DumpOff&&) = delete;
  DumpOff& operator=(DumpOff&&) = delete;
  ~DumpOff() { set_dump_config({}); }
};

}  // namespace

TEST_CASE("sparse LU dump: Matrix Market writer")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("lu_dump_writer");
  const auto p = small_pattern();
  const std::vector<double> v {4.0, 2.0, 3.0, 1.0, 0.1};
  const auto file = dir / "m.mtx";
  REQUIRE(write_matrix_market(file, p, v, "line one\nline two"));
  CHECK(read_file(file)
        == "%%MatrixMarket matrix coordinate real general\n"
           "% line one\n"
           "% line two\n"
           "3 3 5\n"
           "1 1 4\n"
           "3 1 2\n"
           "2 2 3\n"
           "1 3 1\n"
           "3 3 0.1\n");
  // a value vector of the wrong size is refused
  const std::vector<double> short_v {1.0};
  CHECK_FALSE(write_matrix_market(dir / "bad.mtx", p, short_v));
  std::filesystem::remove_all(dir);
}

TEST_CASE("sparse LU dump: labels")  // NOLINT
{
  CHECK(current_dump_label() == "lu");
  {
    const DumpLabel outer {"acpf b/1 isl:0"};
    CHECK(current_dump_label() == "acpf_b_1_isl_0");
    {
      const DumpLabel inner {"x"};
      CHECK(current_dump_label() == "x");
    }
    CHECK(current_dump_label() == "acpf_b_1_isl_0");
  }
  CHECK(current_dump_label() == "lu");
}

TEST_CASE("sparse LU dump: off by default, once per label and kind")  // NOLINT
{
  const DumpOff restore;
  const auto p = small_pattern();
  const std::vector<double> v {4.0, 2.0, 3.0, 1.0, 5.0};

  set_dump_config({});
  CHECK_FALSE(dump_enabled());
  CHECK(dump_matrix(p, v, "k").empty());

  const auto dir = gtopt::test::unique_test_dir("lu_dump_hook");
  // the cap counts files: each of these dumps is four (scaled, raw, Dr,
  // Dc), so 12 files hold three dumps
  set_dump_config({.dir = dir / "sub", .max_files = 12});
  REQUIRE(dump_enabled());
  {
    const DumpLabel lbl {"b1"};
    const auto f = dump_matrix(p, v, "jac");
    CHECK(f == dir / "sub" / "b1_jac.mtx");
    CHECK(std::filesystem::exists(f));
    // the second matrix of the same label and kind is not written
    CHECK(dump_matrix(p, v, "jac").empty());
    CHECK_FALSE(dump_matrix(p, v, "ptdf").empty());
  }
  {
    const DumpLabel lbl {"b2"};
    CHECK_FALSE(dump_matrix(p, v, "jac").empty());
    // the cap (12 files) is reached: a fourth dump is not written, not
    // even its scaled file
    CHECK(dump_matrix(p, v, "ptdf").empty());
    CHECK_FALSE(std::filesystem::exists(dir / "sub" / "b2_ptdf.mtx"));
  }
  CHECK(dump_config().max_files == 12);
  {
    std::size_t files = 0;
    for ([[maybe_unused]] const auto& e :
         std::filesystem::directory_iterator(dir / "sub"))
    {
      ++files;
    }
    CHECK(files == 12);
  }
  set_dump_config({});
  CHECK_FALSE(dump_enabled());
  std::filesystem::remove_all(dir);
}

TEST_CASE("sparse LU dump: raw matrix and scales")  // NOLINT
{
  const DumpOff restore;
  const auto p = small_pattern();
  // scaled values; Dr = (2, 1, 1), Dc = (1, 1, 10)
  const std::vector<double> v {4.0, 2.0, 3.0, 1.0, 5.0};
  const std::vector<double> dr {2.0, 1.0, 1.0};
  const std::vector<double> dc {1.0, 1.0, 10.0};
  const auto dir = gtopt::test::unique_test_dir("lu_dump_scaled");
  set_dump_config({.dir = dir});
  const DumpLabel lbl {"s"};
  const auto f = dump_matrix(p, v, "jac", dr, dc);
  REQUIRE(f == dir / "s_jac.mtx");
  const auto raw = read_file(dir / "s_jac_raw.mtx");
  // raw = scaled / (dr_i * dc_j)
  CHECK(raw.contains("\n1 1 2\n"));
  CHECK(raw.contains("\n3 1 2\n"));
  CHECK(raw.contains("\n1 3 0.05\n"));
  CHECK(raw.contains("\n3 3 0.5\n"));
  const auto drf = read_file(dir / "s_jac_dr.mtx");
  CHECK(drf.starts_with("%%MatrixMarket matrix array real general\n"));
  CHECK(drf.ends_with("3 1\n2\n1\n1\n"));
  CHECK(read_file(dir / "s_jac_dc.mtx").ends_with("3 1\n1\n1\n10\n"));
  // no scales: ones, raw = scaled
  const DumpLabel lbl2 {"u"};
  REQUIRE_FALSE(dump_matrix(p, v, "jac").empty());
  CHECK(read_file(dir / "u_jac_dc.mtx").ends_with("3 1\n1\n1\n1\n"));
  // wrong scale size: nothing written
  const DumpLabel lbl3 {"w"};
  const std::vector<double> bad {1.0};
  CHECK(dump_matrix(p, v, "jac", bad).empty());
  set_dump_config({});
  std::filesystem::remove_all(dir);
}

TEST_CASE("sparse LU dump: sequence mode writes every call")  // NOLINT
{
  const DumpOff restore;
  const auto p = small_pattern();
  std::vector<double> v {4.0, 2.0, 3.0, 1.0, 5.0};
  const auto dir = gtopt::test::unique_test_dir("lu_dump_seq");
  // 7 files: three one-file dumps and one four-file dump
  set_dump_config({.dir = dir, .max_files = 7, .sequence = true});
  REQUIRE(dump_config().sequence);
  const DumpLabel lbl {"seg1"};
  const auto f0 = dump_matrix(p, v, "newton");
  CHECK(f0 == dir / "seg1_newton_k000000.mtx");
  v[0] = 7.0;
  const auto f1 = dump_matrix(p, v, "newton");
  CHECK(f1 == dir / "seg1_newton_k000001.mtx");
  CHECK(read_file(f1).contains("\n1 1 7\n"));
  CHECK(read_file(f0).contains("\n1 1 4\n"));
  // identity scales: no raw / scale files in sequence mode
  CHECK_FALSE(std::filesystem::exists(dir / "seg1_newton_k000000_raw.mtx"));
  CHECK_FALSE(std::filesystem::exists(dir / "seg1_newton_k000000_dr.mtx"));
  // a counter per (label, kind)
  CHECK(dump_matrix(p, v, "reinit") == dir / "seg1_reinit_k000000.mtx");
  // with scales the raw and scale files are written
  const std::vector<double> dr {2.0, 1.0, 1.0};
  const auto f3 = dump_matrix(p, v, "scaled", dr);
  CHECK(f3 == dir / "seg1_scaled_k000000.mtx");
  CHECK(std::filesystem::exists(dir / "seg1_scaled_k000000_raw.mtx"));
  // the cap (7 files) is reached
  CHECK(dump_matrix(p, v, "newton").empty());
  // a new configuration restarts the counters
  set_dump_config({.dir = dir / "again", .sequence = true});
  CHECK(dump_matrix(p, v, "newton")
        == dir / "again" / "seg1_newton_k000000.mtx");
  set_dump_config({});
  std::filesystem::remove_all(dir);
}

TEST_CASE("sparse LU dump: a failed write is reported once")  // NOLINT
{
  const DumpOff restore;
  const auto p = small_pattern();
  const std::vector<double> v {4.0, 2.0, 3.0, 1.0, 5.0};
  const auto dir = gtopt::test::unique_test_dir("lu_dump_fail");
  // the dump directory is a regular file: ensure_dir fails
  const auto blocker = dir / "not_a_dir";
  {
    std::ofstream os(blocker);
    os << "x";
  }
  for (const bool sequence : {false, true}) {
    CAPTURE(sequence);
    const gtopt::test::LogCapture logs {std::size_t {1} << 10U,
                                        spdlog::level::warn};
    set_dump_config({.dir = blocker, .sequence = sequence});
    const DumpLabel lbl {"f"};
    CHECK(dump_matrix(p, v, "jac").empty());
    CHECK(dump_matrix(p, v, "jac2").empty());
    CHECK_FALSE(std::filesystem::exists(blocker / "f_jac.mtx"));
    // one warning, naming the path the file layer could not create
    std::size_t warnings = 0;
    for (const auto& m : logs.messages()) {
      if (m.contains("sparse LU dump:")) {
        ++warnings;
        CHECK(m.contains("not_a_dir"));
      }
    }
    CHECK(warnings == 1);
  }
  set_dump_config({});
  std::filesystem::remove_all(dir);
}

TEST_CASE("sparse LU dump: Matrix Market vector writer")  // NOLINT
{
  // The Dr / Dc scales of a dump are written as `array real general`
  // n x 1 files; values in shortest round-trip form.
  const auto dir = gtopt::test::unique_test_dir("lu_dump_vector");
  const std::vector<double> v {1.5, -2.0, 0.25};
  const auto file = dir / "v.mtx";
  REQUIRE(write_matrix_market_vector(file, v, "row scale"));
  CHECK(read_file(file)
        == "%%MatrixMarket matrix array real general\n"
           "% row scale\n"
           "3 1\n"
           "1.5\n"
           "-2\n"
           "0.25\n");
  // no comment, empty vector: header and size line only
  const auto empty = dir / "e.mtx";
  REQUIRE(write_matrix_market_vector(empty, std::vector<double> {}));
  CHECK(read_file(empty) == "%%MatrixMarket matrix array real general\n0 1\n");
  std::filesystem::remove_all(dir);
}
