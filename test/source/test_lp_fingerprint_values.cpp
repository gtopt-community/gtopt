// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_fingerprint_values.cpp
 * @brief     Fingerprint v2: value Merkle digests (level 2), flat LP hash
 *            (level 3), JSON output
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/planning_options_lp.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

struct FpvLp
{
  std::vector<SparseCol> cols;
  std::vector<SparseRow> rows;
};

/// Two generators and one bus balance row, block context.
[[nodiscard]] FpvLp fpv_make_lp(double g2_cost = 20.0, double demand = 50.0)
{
  const auto ctx = make_block_context(
      make_uid<Scenario>(1), make_uid<Stage>(1), make_uid<Block>(1));
  FpvLp lp;
  lp.cols = {
      SparseCol {
          .uppb = 100.0,
          .cost = 10.0,
          .class_name = "Generator",
          .variable_name = "generation",
          .variable_uid = Uid {1},
          .context = ctx,
      },
      SparseCol {
          .uppb = 100.0,
          .cost = g2_cost,
          .class_name = "Generator",
          .variable_name = "generation",
          .variable_uid = Uid {2},
          .context = ctx,
      },
  };
  SparseRow bal {
      .lowb = demand,
      .uppb = demand,
      .class_name = "Bus",
      .constraint_name = "balance",
      .variable_uid = Uid {1},
      .context = ctx,
  };
  bal[ColIndex {0}] = 1.0;
  bal[ColIndex {1}] = 1.0;
  lp.rows = {bal};
  return lp;
}

[[nodiscard]] const FingerprintElementDigest* fpv_element(
    const LpFingerprint& fp, std::string_view cls, Uid uid)
{
  for (const auto& c : fp.value_classes) {
    if (c.class_name != cls) {
      continue;
    }
    for (const auto& e : c.elements) {
      if (e.uid == uid) {
        return &e;
      }
    }
  }
  return nullptr;
}

[[nodiscard]] std::string fpv_read_text(const std::filesystem::path& p)
{
  std::ifstream in(p);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST_CASE("LpFingerprint level 1 computes no value digests")  // NOLINT
{
  const auto lp = fpv_make_lp();
  const auto fp = compute_lp_fingerprint(lp.cols, lp.rows);
  CHECK(fp.level == 1);
  CHECK(fp.value_classes.empty());
  CHECK(fp.values_exact.empty());
  CHECK(fp.incidence.empty());
  CHECK_FALSE(fp.structural_hash.empty());
}

TEST_CASE("LpFingerprint level 2 value digests")  // NOLINT
{
  const auto base_lp = fpv_make_lp();
  const auto base = compute_lp_fingerprint(base_lp.cols, base_lp.rows, 2);

  REQUIRE(base.value_classes.size() == 2);
  CHECK(base.value_classes[0].class_name == "Bus");
  CHECK(base.value_classes[1].class_name == "Generator");
  CHECK(base.values_exact.size() == 64);
  CHECK(base.values_rounded.size() == 64);
  const auto* g1 = fpv_element(base, "Generator", Uid {1});
  REQUIRE(g1 != nullptr);
  CHECK(g1->cols == 1);
  CHECK(g1->rows == 0);

  SUBCASE("deterministic")
  {
    const auto again = compute_lp_fingerprint(base_lp.cols, base_lp.rows, 2);
    CHECK(again.values_exact == base.values_exact);
    CHECK(again.values_rounded == base.values_rounded);
  }

  SUBCASE("incidence counts nonzeros per (row class, col class)")
  {
    REQUIRE(base.incidence.size() == 1);
    CHECK(base.incidence[0].row_class == "Bus");
    CHECK(base.incidence[0].col_class == "Generator");
    CHECK(base.incidence[0].nnz == 2);
  }

  SUBCASE("a cost change names exactly that element")
  {
    const auto lp = fpv_make_lp(21.0);
    const auto fp = compute_lp_fingerprint(lp.cols, lp.rows, 2);
    CHECK(fp.structural_hash == base.structural_hash);
    CHECK(fp.values_exact != base.values_exact);
    CHECK(fpv_element(fp, "Generator", Uid {2})->exact
          != fpv_element(base, "Generator", Uid {2})->exact);
    CHECK(fpv_element(fp, "Generator", Uid {1})->exact
          == fpv_element(base, "Generator", Uid {1})->exact);
    CHECK(fpv_element(fp, "Bus", Uid {1})->exact
          == fpv_element(base, "Bus", Uid {1})->exact);
  }

  SUBCASE("a RHS change names the row's element")
  {
    const auto lp = fpv_make_lp(20.0, 51.0);
    const auto fp = compute_lp_fingerprint(lp.cols, lp.rows, 2);
    CHECK(fpv_element(fp, "Bus", Uid {1})->exact
          != fpv_element(base, "Bus", Uid {1})->exact);
    CHECK(fpv_element(fp, "Generator", Uid {2})->exact
          == fpv_element(base, "Generator", Uid {2})->exact);
  }

  SUBCASE("last-bit noise: exact differs, rounded does not")
  {
    const auto lp = fpv_make_lp(std::nextafter(20.0, 21.0));
    const auto fp = compute_lp_fingerprint(lp.cols, lp.rows, 2);
    CHECK(fp.values_exact != base.values_exact);
    CHECK(fp.values_rounded == base.values_rounded);
  }

  SUBCASE("column order does not matter (identity-keyed coefficients)")
  {
    auto lp = fpv_make_lp();
    std::swap(lp.cols[0], lp.cols[1]);
    lp.rows[0].cmap.clear();
    lp.rows[0][ColIndex {0}] = 1.0;
    lp.rows[0][ColIndex {1}] = 1.0;
    const auto fp = compute_lp_fingerprint(lp.cols, lp.rows, 2);
    CHECK(fp.values_exact == base.values_exact);
  }

  SUBCASE("an injected row shows up in its own class")
  {
    auto lp = fpv_make_lp();
    SparseRow injected {
        .lowb = 0.0,
        .uppb = 0.0,
        .class_name = "UserConstraint",
        .constraint_name = "uc",
        .variable_uid = Uid {7},
        .context = lp.rows[0].context,
    };
    injected[ColIndex {1}] = 1.0;
    lp.rows.push_back(injected);
    const auto fp = compute_lp_fingerprint(lp.cols, lp.rows, 2);
    REQUIRE(fp.value_classes.size() == 3);
    CHECK(fp.value_classes[2].class_name == "UserConstraint");
    CHECK(fpv_element(fp, "UserConstraint", Uid {7})->rows == 1);
    CHECK(fpv_element(fp, "Generator", Uid {2})->exact
          == fpv_element(base, "Generator", Uid {2})->exact);
  }
}

TEST_CASE("flat_lp_hash is exact and order sensitive")  // NOLINT
{
  FlatLinearProblem flat;
  flat.ncols = 2;
  flat.nrows = 1;
  flat.matbeg = {0, 1, 2};
  flat.matind = {0, 0};
  flat.matval = {1.0, 1.0};
  flat.collb = {0.0, 0.0};
  flat.colub = {100.0, 100.0};
  flat.objval = {10.0, 20.0};
  flat.rowlb = {50.0};
  flat.rowub = {50.0};
  const auto h = flat_lp_hash(flat);
  CHECK(h.size() == 64);
  CHECK(flat_lp_hash(flat) == h);

  auto other = flat;
  other.objval[1] = std::nextafter(20.0, 21.0);
  CHECK(flat_lp_hash(other) != h);

  other = flat;
  other.colint = {1};
  CHECK(flat_lp_hash(other) != h);

  other = flat;
  other.scale_objective = 1000.0;
  CHECK(flat_lp_hash(other) != h);
}

TEST_CASE("fingerprint JSON: v1 unchanged, v2 adds value trees")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("fp_values_json");
  const auto lp = fpv_make_lp();

  const auto v1 = dir / "v1.json";
  write_lp_fingerprint(compute_lp_fingerprint(lp.cols, lp.rows), v1.string());
  const auto t1 = fpv_read_text(v1);
  CHECK(t1.find("\"version\": 1") != std::string::npos);
  CHECK(t1.find("\"values\"") == std::string::npos);
  CHECK(t1.find("\"level\"") == std::string::npos);

  auto fp = compute_lp_fingerprint(lp.cols, lp.rows, 3);
  fp.flat_hash = std::string(64, 'a');
  fp.flat_nnz = 2;
  const auto v2 = dir / "v2.json";
  write_lp_fingerprint(fp, v2.string());
  const auto t2 = fpv_read_text(v2);
  CHECK(t2.find("\"version\": 2") != std::string::npos);
  CHECK(t2.find("\"level\": 3") != std::string::npos);
  CHECK(t2.find("\"incidence\"") != std::string::npos);
  CHECK(t2.find(fp.values_exact) != std::string::npos);
  CHECK(t2.find("\"flat\"") != std::string::npos);

  const auto summary = fingerprint_summary_json(fp);
  CHECK(summary.find(fp.structural_hash) != std::string::npos);
  CHECK(summary.find(fp.values_rounded) != std::string::npos);
  CHECK(summary.find(fp.flat_hash) != std::string::npos);

  std::filesystem::remove_all(dir);
}

TEST_CASE("fingerprint level resolution from planning options")  // NOLINT
{
  SUBCASE("off by default")
  {
    const PlanningOptionsLP opts {PlanningOptions {}};
    CHECK(opts.fingerprint_level() == 0);
    CHECK_FALSE(opts.lp_fingerprint());
    CHECK_FALSE(opts.run_manifest());
  }
  SUBCASE("lp_fingerprint alone is level 1")
  {
    PlanningOptions po;
    po.lp_fingerprint = true;
    const PlanningOptionsLP opts {po};
    CHECK(opts.fingerprint_level() == 1);
    const auto m = opts.resolve_lp_matrix_options({});
    CHECK(m.compute_fingerprint);
    CHECK(m.fingerprint_level == 1);
  }
  SUBCASE("integrity level implies lp_fingerprint, clamped to 3")
  {
    PlanningOptions po;
    po.integrity_options.fingerprint_level = 9;
    const PlanningOptionsLP opts {po};
    CHECK(opts.lp_fingerprint());
    CHECK(opts.fingerprint_level() == 3);
  }
  SUBCASE("lp_fingerprint wins over an explicit level 0")
  {
    PlanningOptions po;
    po.lp_fingerprint = true;
    po.integrity_options.fingerprint_level = 0;
    CHECK(PlanningOptionsLP {po}.fingerprint_level() == 1);
  }
  SUBCASE("deterministic implies the manifest")
  {
    PlanningOptions po;
    po.integrity_options.deterministic = true;
    const PlanningOptionsLP opts {po};
    CHECK(opts.deterministic());
    CHECK(opts.run_manifest());
  }
}
