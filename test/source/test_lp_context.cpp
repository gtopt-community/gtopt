// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <unordered_set>

#include <doctest/doctest.h>
#include <gtopt/label_maker.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

using namespace gtopt;

TEST_CASE("LpContext type aliases")
{
  SUBCASE("StageContext is a 2-tuple")
  {
    const auto ctx = StageContext {make_uid<Scenario>(0), make_uid<Stage>(1)};
    CHECK(std::get<0>(ctx) == 0);
    CHECK(std::get<1>(ctx) == 1);
  }

  SUBCASE("BlockContext is a 3-tuple")
  {
    const auto ctx = BlockContext {
        make_uid<Scenario>(0), make_uid<Stage>(1), make_uid<Block>(2)};
    CHECK(std::get<0>(ctx) == 0);
    CHECK(std::get<1>(ctx) == 1);
    CHECK(std::get<2>(ctx) == 2);
  }
}

TEST_CASE("make_stage_context factory")
{
  SUBCASE("accepts strong UID types")
  {
    const auto ctx =
        make_stage_context(make_uid<Scenario>(3), make_uid<Stage>(7));
    CHECK(std::get<0>(ctx) == 3);
    CHECK(std::get<1>(ctx) == 7);
  }

  SUBCASE("result is a StageContext")
  {
    const StageContext ctx =
        make_stage_context(make_uid<Scenario>(0), make_uid<Stage>(0));
    CHECK(std::get<0>(ctx) == 0);
    CHECK(std::get<1>(ctx) == 0);
  }
}

TEST_CASE("make_block_context factory")
{
  SUBCASE("accepts strong UID types")
  {
    const auto ctx = make_block_context(
        make_uid<Scenario>(1), make_uid<Stage>(2), make_uid<Block>(3));
    CHECK(std::get<0>(ctx) == 1);
    CHECK(std::get<1>(ctx) == 2);
    CHECK(std::get<2>(ctx) == 3);
  }
}

TEST_CASE("TupleHash")
{
  SUBCASE("hashes StageContext")
  {
    const TupleHash hasher;
    const auto a = StageContext {make_uid<Scenario>(0), make_uid<Stage>(1)};
    const auto b = StageContext {make_uid<Scenario>(0), make_uid<Stage>(1)};
    const auto c = StageContext {make_uid<Scenario>(0), make_uid<Stage>(2)};

    CHECK(hasher(a) == hasher(b));
    CHECK(hasher(a) != hasher(c));
  }

  SUBCASE("hashes BlockContext")
  {
    const TupleHash hasher;
    const auto a = BlockContext {
        make_uid<Scenario>(0), make_uid<Stage>(1), make_uid<Block>(2)};
    const auto b = BlockContext {
        make_uid<Scenario>(0), make_uid<Stage>(1), make_uid<Block>(2)};
    const auto c = BlockContext {
        make_uid<Scenario>(0), make_uid<Stage>(1), make_uid<Block>(3)};

    CHECK(hasher(a) == hasher(b));
    CHECK(hasher(a) != hasher(c));
  }

  SUBCASE("usable as key in unordered_set")
  {
    std::unordered_set<BlockContext, TupleHash> contexts;
    contexts.insert(make_block_context(
        make_uid<Scenario>(0), make_uid<Stage>(0), make_uid<Block>(0)));
    contexts.insert(make_block_context(
        make_uid<Scenario>(0), make_uid<Stage>(0), make_uid<Block>(1)));
    contexts.insert(make_block_context(make_uid<Scenario>(0),
                                       make_uid<Stage>(0),
                                       make_uid<Block>(0)));  // duplicate

    CHECK(contexts.size() == 2);
  }
}

TEST_CASE("SparseColLabelHash spreads (uid, block) labels")  // NOLINT
{
  // Regression: the previous shift-xor `hash_combine` mapped the labels of
  // one class over (uid, block) to ~2 % distinct hash values, so the eager
  // LP label dedup maps turned into long chains and the LP build went
  // quadratic in the number of blocks.  Every distinct label must now
  // hash to a distinct value (a 64-bit collision here is ~1e-8 likely).
  constexpr int n_uids = 120;
  constexpr int n_blocks = 2000;
  const SparseColLabelHash hasher;
  std::unordered_set<std::size_t> hashes;
  hashes.reserve(static_cast<std::size_t>(n_uids) * n_blocks);
  for (int u = 1; u <= n_uids; ++u) {
    for (int b = 1; b <= n_blocks; ++b) {
      hashes.insert(hasher(SparseColLabel {
          .class_name = "Line",
          .variable_name = "flowp",
          .variable_uid = Uid {u},
          .context = make_block_context(
              make_uid<Scenario>(1), make_uid<Stage>(1), make_uid<Block>(b)),
      }));
    }
  }
  CHECK(hashes.size() == static_cast<std::size_t>(n_uids) * n_blocks);

  SUBCASE("scenario / stage axes are spread too")
  {
    std::unordered_set<std::size_t> st;
    for (int s = 1; s <= 50; ++s) {
      for (int t = 1; t <= 50; ++t) {
        for (int b = 1; b <= 10; ++b) {
          st.insert(TupleHash {}(make_block_context(
              make_uid<Scenario>(s), make_uid<Stage>(t), make_uid<Block>(b))));
        }
      }
    }
    CHECK(st.size() == std::size_t {50} * 50 * 10);
  }
}

TEST_CASE("LpContext variant")
{
  SUBCASE("default is monostate")
  {
    const LpContext ctx {};
    CHECK(std::holds_alternative<std::monostate>(ctx));
  }

  SUBCASE("holds StageContext")
  {
    const LpContext ctx =
        StageContext {make_uid<Scenario>(0), make_uid<Stage>(1)};
    CHECK(std::holds_alternative<StageContext>(ctx));
    const auto& sc = std::get<StageContext>(ctx);
    CHECK(std::get<0>(sc) == 0);
    CHECK(std::get<1>(sc) == 1);
  }

  SUBCASE("holds BlockContext")
  {
    const LpContext ctx = BlockContext {
        make_uid<Scenario>(0),
        make_uid<Stage>(1),
        make_uid<Block>(2),
    };
    CHECK(std::holds_alternative<BlockContext>(ctx));
  }
}

TEST_CASE("SparseCol context field")
{
  SUBCASE("default context is monostate")
  {
    const SparseCol col {};
    CHECK(std::holds_alternative<std::monostate>(col.context));
  }

  SUBCASE("block context via designated initializer")
  {
    const auto ctx = make_block_context(
        make_uid<Scenario>(0), make_uid<Stage>(1), make_uid<Block>(2));
    const SparseCol col {
        .class_name = "Bus",
        .variable_name = "theta",
        .variable_uid = Uid {5},
        .context = ctx,
    };
    CHECK(std::holds_alternative<BlockContext>(col.context));
    const auto& bc = std::get<BlockContext>(col.context);
    CHECK(std::get<0>(bc) == 0);
    CHECK(std::get<1>(bc) == 1);
    CHECK(std::get<2>(bc) == 2);
  }

  SUBCASE("stage context via designated initializer")
  {
    const SparseCol col {
        .context =
            make_stage_context(make_uid<Scenario>(3), make_uid<Stage>(4)),
    };
    CHECK(std::holds_alternative<StageContext>(col.context));
  }
}

TEST_CASE("SparseRow context field")
{
  SUBCASE("default context is monostate")
  {
    const SparseRow row {};
    CHECK(std::holds_alternative<std::monostate>(row.context));
  }

  SUBCASE("block context via designated initializer")
  {
    const auto ctx = make_block_context(
        make_uid<Scenario>(0), make_uid<Stage>(0), make_uid<Block>(1));
    auto row =
        SparseRow {
            .context = ctx,
        }
            .equal(0);
    CHECK(std::holds_alternative<BlockContext>(row.context));
    CHECK(row.lowb == doctest::Approx(0.0));
    CHECK(row.uppb == doctest::Approx(0.0));
  }

  SUBCASE("metadata fields for lazy name generation")
  {
    const auto ctx = make_block_context(
        make_uid<Scenario>(0), make_uid<Stage>(1), make_uid<Block>(2));
    auto row =
        SparseRow {
            .class_name = "Bus",
            .constraint_name = "bal",
            .variable_uid = Uid {3},
            .context = ctx,
        }
            .equal(0);
    CHECK(row.class_name == "Bus");
    CHECK(row.constraint_name == "bal");
    CHECK(row.variable_uid == Uid {3});
    CHECK(std::holds_alternative<BlockContext>(row.context));

    // Verify make_row_label at all produces the expected label
    // from row metadata + context.
    constexpr LabelMaker lm {LpNamesLevel::all};
    CHECK(lm.make_row_label(row) == "bus_bal_3_0_1_2");
  }
}
