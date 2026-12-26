// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// `options.output_dense_integer` (default true): the `_sol` streams of
// integer / binary LP columns are written DENSE (explicit 0 rows), like the
// dual tables.  The continuous streams have their own option,
// `output_dense_continuous` (test_output_dense_continuous.cpp).
//
//   1) LinearInterface records the declared integer columns; the record
//      survives `relax_integers` / `set_continuous` (the post-MIP
//      dual-recovery relaxation) and `clone`, and `load_flat` resets it.
//   2) OutputContext marks integer `_sol` streams dense by
//      `output_dense_integer` and the others by `output_dense_continuous`,
//      independently.
//   3) End to end (PSPS feeder: the LineCommitment opens the line in block
//      1, the Commitment unit is off there): status streams carry the 0
//      rows in Parquet and CSV, `per_phase` and `per_scene`.
//   4) `output_dense_integer = false` writes the former sparse files: the
//      status file is the dense one minus its 0 rows, every other file is
//      byte-identical.

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

#include "solver_test_helpers.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] bool tdi_mip_available()
{
  return SolverRegistry::instance().has_mip_solver();
}

/// PSPS feeder: free g1 at b1 serves 100 MW at b2 through l1_2.  Keeping
/// the line closed costs `status_cost` $/h: 200 000 in block 1 (> the
/// 1000 · 100 shed cost, so the line OPENS) and 10 in block 2 (closed).
/// g1 carries a Commitment with a no-load cost: off (u = 0) in block 1,
/// where it has nothing to serve, on in block 2.
[[nodiscard]] std::string tdi_feeder_json(const std::filesystem::path& out,
                                          std::string_view format,
                                          std::string_view partition,
                                          std::optional<bool> dense,
                                          std::string_view continuous = "none")
{
  std::string json = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_directory": ")";
  json += out.generic_string();
  json += R"(",
      "output_format": ")";
  json += format;
  json += R"(",
      "output_compression": "uncompressed",
      "output_partition": ")";
  json += partition;
  json += "\",";
  if (dense.has_value()) {
    json += *dense ? R"("output_dense_integer": true,)"
                   : R"("output_dense_integer": false,)";
  }
  json += R"(
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": false,
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "continuous_phases": ")";
  json += continuous;
  json += R"("
      }
    },
    "simulation": {
      "block_array": [
        { "uid": 1, "duration": 1 },
        { "uid": 2, "duration": 1 }
      ],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 2,
          "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    },
    "system": {
      "name": "dense_feeder",
      "bus_array": [
        { "uid": 1, "name": "b1" },
        { "uid": 2, "name": "b2" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 500,
          "gcost": 0, "capacity": 500 }
      ],
      "commitment_array": [
        { "uid": 1, "name": "g1_uc", "generator": "g1",
          "noload_cost": 1.0, "pmin": 0, "initial_status": 0 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d2", "bus": "b2", "lmax": 100.0 }
      ],
      "line_array": [
        { "uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2",
          "tmax_ab": 200, "tmax_ba": 200 }
      ],
      "line_commitment_array": [
        { "uid": 1, "name": "l1_2_psps", "line": "l1_2",
          "status_cost": [[[200000.0, 10.0]]] }
      ]
    }
  })";
  return json;
}

/// Solve the feeder and write its output.
void tdi_run(const std::string& json)
{
  Planning planning;
  planning.merge(parse_planning_json(json));
  PlanningLP planning_lp(solver_test::with_mip_solver(std::move(planning)));
  REQUIRE(planning_lp.resolve().has_value());
  planning_lp.write_out();
}

/// (block uid → value) rows of one long-form table.
using BlockValues = std::multimap<int, double>;

void tdi_collect(const arrow::Table& table, BlockValues& out)
{
  const auto block = table.GetColumnByName("block");
  const auto value = table.GetColumnByName("value");
  REQUIRE(block != nullptr);
  REQUIRE(value != nullptr);
  REQUIRE(block->num_chunks() == value->num_chunks());
  for (int c = 0; c < block->num_chunks(); ++c) {
    const auto& b = block->chunk(c);
    const auto& v = value->chunk(c);
    for (int64_t i = 0; i < b->length(); ++i) {
      const auto uid =
          checked_integral<int>(test_helpers::chunk_value_at(b, i));
      REQUIRE(uid.has_value());
      out.emplace(uid.value_or(0), test_helpers::chunk_value_at(v, i));
    }
  }
}

/// Every row of stream `<cls>/<stem>` under @p out (Parquet dataset or CSV
/// shards, any partition).
[[nodiscard]] BlockValues tdi_read(const std::filesystem::path& out,
                                   std::string_view format,
                                   std::string_view cls,
                                   std::string_view stem)
{
  BlockValues rows;
  const auto dir = out / cls;
  if (!std::filesystem::exists(dir)) {
    return rows;
  }
  if (format == "parquet") {
    const auto dataset = dir / (std::string {stem} + ".parquet");
    if (!std::filesystem::exists(dataset)) {
      return rows;
    }
    for (const auto& e : std::filesystem::recursive_directory_iterator(dataset))
    {
      if (!e.is_regular_file()) {
        continue;
      }
      auto leaf = e.path();
      leaf.replace_extension();
      const auto table = parquet_read_table(leaf);
      REQUIRE(table.has_value());
      tdi_collect(**table, rows);
    }
    return rows;
  }
  const auto prefix = std::string {stem} + "_s";
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    if (!e.path().filename().string().starts_with(prefix)) {
      continue;
    }
    auto leaf = e.path();
    leaf.replace_extension();
    // Output reader: a header-only (all-zero sparse) shard reads back
    // as an empty table instead of an error.
    const auto table = read_csv_output_table(leaf);
    REQUIRE(table.has_value());
    tdi_collect(**table, rows);
  }
  return rows;
}

[[nodiscard]] std::string tdi_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// Relative path → bytes of every regular file under @p root.
[[nodiscard]] std::map<std::string, std::string> tdi_tree(
    const std::filesystem::path& root)
{
  std::map<std::string, std::string> files;
  for (const auto& e : std::filesystem::recursive_directory_iterator(root)) {
    if (e.is_regular_file()) {
      files.emplace(std::filesystem::relative(e.path(), root).generic_string(),
                    tdi_slurp(e.path()));
    }
  }
  return files;
}

/// The rows of one CSV output shard, read with the library OUTPUT reader
/// (`read_csv_output_table`; the strict numeric INPUT reader
/// `csv_read_table` refuses a header-only shard, whose columns Arrow
/// infers as null, e.g. an all-zero sparse `shutdown_sol`): per row, every
/// column but `value` in file order (scenario, stage, block, uid and, under
/// `per_scene`, phase) and the `value`.
using TdiRow = std::pair<std::vector<double>, double>;

[[nodiscard]] std::vector<TdiRow> tdi_rows(const std::filesystem::path& file)
{
  auto leaf = file;
  leaf.replace_extension();
  const auto read = read_csv_output_table(leaf);
  REQUIRE(read.has_value());
  const auto& table = **read;
  std::vector<TdiRow> rows;
  bool has_value = false;
  for (int c = 0; c < table.num_columns(); ++c) {
    const bool is_value = table.field(c)->name() == "value";
    has_value = has_value || is_value;
    std::size_t r = 0;
    for (const auto& chunk : table.column(c)->chunks()) {
      for (int64_t i = 0; i < chunk->length(); ++i, ++r) {
        if (c == 0) {
          rows.emplace_back();
        }
        REQUIRE(r < rows.size());
        const double x = test_helpers::chunk_value_at(chunk, i);
        if (is_value) {
          rows[r].second = x;
        } else {
          rows[r].first.push_back(x);
        }
      }
    }
    REQUIRE(r == rows.size());
  }
  REQUIRE(has_value);
  return rows;
}

}  // namespace

TEST_CASE("LinearInterface declared integer columns survive relaxation")
{
  LinearInterface li;
  const auto c0 = li.add_col(SparseCol {.uppb = 10.0, .cost = 1.0});
  const auto c1 = li.add_col(SparseCol {
      .uppb = 1.0,
      .cost = 1.0,
      .is_integer = true,
  });
  const auto c2 = li.add_col(SparseCol {.uppb = 5.0, .cost = 1.0});
  li.set_integer(c2);
  li.set_integer(c2);  // idempotent: recorded once

  CHECK_FALSE(li.col_declared_integer(c0));
  CHECK(li.col_declared_integer(c1));
  CHECK(li.col_declared_integer(c2));
  CHECK(li.declared_integer_cols().size() == 2);

  SUBCASE("relax_integers / set_continuous keep the declaration")
  {
    std::ignore = li.relax_integers();
    li.set_continuous(c1);
    CHECK_FALSE(li.is_integer(c1));
    CHECK(li.col_declared_integer(c1));
    CHECK(li.col_declared_integer(c2));
  }

  SUBCASE("clone copies the record")
  {
    const auto copy = li.clone();
    CHECK(copy.col_declared_integer(c1));
    CHECK(copy.col_declared_integer(c2));
    CHECK_FALSE(copy.col_declared_integer(c0));
  }

  SUBCASE("load_flat resets the record from colint")
  {
    if (!tdi_mip_available()) {
      return;
    }
    LinearProblem lp("dense_int");
    std::ignore = lp.add_col({.uppb = 1.0, .cost = 1.0});
    std::ignore = lp.add_col({.uppb = 1.0, .cost = 1.0, .is_integer = true});
    const auto flat = lp.flatten(LpMatrixOptions {});
    LinearInterface li2(solver_test::first_mip_solver());
    li2.load_flat(flat);
    li2.load_flat(flat);  // reconstruct-style reload: no duplicates
    REQUIRE(li2.declared_integer_cols().size() == 1);
    CHECK(li2.col_declared_integer(ColIndex {1}));
    CHECK_FALSE(li2.col_declared_integer(ColIndex {0}));
  }
}

TEST_CASE("OutputContext marks integer _sol streams dense")  // NOLINT
{
  // One bus, a 40-100 MW unit with a Commitment, 30 MW load.  The
  // Commitment is relaxed (no MIP solver needed): its status stream is
  // still the binary-domain stream and is written dense.
  for (const auto& [option, continuous] :
       {
           std::pair {true, true},
           std::pair {true, false},
           std::pair {false, true},
           std::pair {false, false},
       })
  {
    CAPTURE(option);
    CAPTURE(continuous);
    PlanningOptions popts;
    popts.model_options.demand_fail_cost = 1000.0;
    popts.model_options.use_single_bus = OptBool {true};
    popts.output_dense_integer = option;
    popts.output_dense_continuous = continuous;
    const PlanningOptionsLP options(popts);
    const Simulation simulation {
        .block_array = {{.uid = Uid {1}, .duration = 1.0}},
        .stage_array = {{
            .uid = Uid {1},
            .first_block = 0,
            .count_block = 1,
            .chronological = true,
        }},
        .scenario_array = {{.uid = Uid {1}}},
    };
    System sys {
        .name = "dense_flag",
        .bus_array = {{.uid = Uid {1}, .name = "b1"}},
        .demand_array = {{
            .uid = Uid {1},
            .name = "d1",
            .bus = Uid {1},
            .capacity = 30.0,
        }},
        .generator_array = {{
            .uid = Uid {1},
            .name = "g1",
            .bus = Uid {1},
            .pmax = 100.0,
            .gcost = 10.0,
            .capacity = 100.0,
        }},
    };
    sys.commitment_array = {{
        .uid = Uid {1},
        .name = "g1_uc",
        .generator = Uid {1},
        .noload_cost = 100.0,
        .pmin = 40.0,
        .initial_status = 1.0,
        .relax = true,
    }};
    SimulationLP simulation_lp(simulation, options);
    SystemLP system_lp(sys, simulation_lp);
    auto&& li = system_lp.linear_interface();
    REQUIRE(li.resolve().has_value());

    OutputContext oc(system_lp.system_context(),
                     li,
                     system_lp.scene().uid(),
                     system_lp.phase().uid(),
                     system_lp.phase().is_continuous());
    for (const auto& cm : system_lp.elements<CommitmentLP>()) {
      REQUIRE(cm.add_to_output(oc));
    }
    for (const auto& g : system_lp.elements<GeneratorLP>()) {
      REQUIRE(g.add_to_output(oc));
    }
    const auto dense_of = [&](std::string_view cls, std::string_view fld)
    {
      const OutputContext::ClassFieldName key {cls, fld, "sol"};
      const auto it = oc.fields().find(key);
      REQUIRE(it != oc.fields().end());
      REQUIRE_FALSE(it->second.empty());
      return it->second.front().dense;
    };
    CHECK(dense_of("Commitment", "status") == option);
    CHECK(dense_of("Generator", "generation") == continuous);

    // add_col_sol_integer on an element with nothing to write must not
    // touch the previous element's entry under the same key: the relaxed
    // u here is fractional (30 MW of a 100 MW unit: u = 0.3), and a
    // following non-relaxed element with an empty holder used to snap
    // it to 0 (and mark it dense).
    const auto& scenario = simulation_lp.scenarios().front();
    const auto& stage = simulation_lp.stages().front();
    const auto& cm = system_lp.elements<CommitmentLP>().front();
    const auto* ucols = cm.find_status_cols(scenario, stage);
    REQUIRE(ucols != nullptr);
    STBIndexHolder<ColIndex> u_holder;
    u_holder.emplace(std::tuple {scenario.uid(), stage.uid()}, *ucols);
    const OutputContext::ClassFieldName key {"TdiProbe", "u", "sol"};
    oc.add_col_sol_integer(
        "TdiProbe", "u", Id {Uid {1}, "a"}, u_holder, /*relaxed=*/true);
    const auto it = oc.fields().find(key);
    REQUIRE(it != oc.fields().end());
    REQUIRE(it->second.size() == 1);
    const auto before = it->second.front().entries;
    REQUIRE_FALSE(before.empty());
    CHECK(before.front().second == doctest::Approx(0.3));

    oc.add_col_sol_integer("TdiProbe",
                           "u",
                           Id {Uid {2}, "b"},
                           STBIndexHolder<ColIndex> {},
                           /*relaxed=*/false);
    REQUIRE(it->second.size() == 1);
    CHECK(it->second.front().entries == before);
  }
}

TEST_CASE(  // NOLINT
    "output_dense_integer: status streams keep their 0 rows, continuous "
    "streams follow their own option")
{
  if (!tdi_mip_available()) {
    MESSAGE("no MIP solver: skipped");
    return;
  }
  for (const std::string_view format : {"parquet", "csv"}) {
    for (const std::string_view partition : {"per_phase", "per_scene"}) {
      CAPTURE(format);
      CAPTURE(partition);
      const auto out = test::unique_test_dir("dense_int_out");
      tdi_run(tdi_feeder_json(out, format, partition, std::nullopt));

      // LineCommitment u: open (0) in block 1, closed (1) in block 2.
      const auto lc = tdi_read(out, format, "LineCommitment", "status_sol");
      REQUIRE(lc.size() == 2);
      REQUIRE(lc.count(1) == 1);
      REQUIRE(lc.count(2) == 1);
      CHECK(lc.find(1)->second == doctest::Approx(0.0));
      CHECK(lc.find(2)->second == doctest::Approx(1.0));

      // Commitment u: off in block 1 (nothing to serve), on in block 2.
      const auto uc = tdi_read(out, format, "Commitment", "status_sol");
      REQUIRE(uc.size() == 2);
      REQUIRE(uc.count(1) == 1);
      CHECK(uc.find(1)->second == doctest::Approx(0.0));
      CHECK(uc.find(2)->second == doctest::Approx(1.0));
      // startup / shutdown: one row per block too (dense), zeros included.
      CHECK(tdi_read(out, format, "Commitment", "startup_sol").size() == 2);
      CHECK(tdi_read(out, format, "Commitment", "shutdown_sol").size() == 2);

      // Continuous generation: g1 is idle in block 1 → a 0 row there
      // (output_dense_continuous, default true).
      const auto gen = tdi_read(out, format, "Generator", "generation_sol");
      REQUIRE(gen.size() == 2);
      REQUIRE(gen.count(1) == 1);
      CHECK(gen.find(1)->second == doctest::Approx(0.0));
      CHECK(gen.find(2)->second == doctest::Approx(100.0));

      std::filesystem::remove_all(out);
    }
  }
}

TEST_CASE(  // NOLINT
    "output_dense_integer: a continuous phase still writes status dense")
{
  // continuous_phases = "all" LP-relaxes every integer column: the status
  // columns are built continuous, so the dense mark comes from
  // add_col_sol_integer (binary-domain stream), not from the declared
  // integrality.  Every block keeps its row, zeros included.
  if (!tdi_mip_available()) {
    MESSAGE("no MIP solver: skipped");
    return;
  }
  for (const std::string_view format : {"parquet", "csv"}) {
    CAPTURE(format);
    const auto out = test::unique_test_dir("dense_int_cont");
    tdi_run(tdi_feeder_json(out, format, "per_phase", std::nullopt, "all"));
    CHECK(tdi_read(out, format, "Commitment", "status_sol").size() == 2);
    CHECK(tdi_read(out, format, "Commitment", "startup_sol").size() == 2);
    CHECK(tdi_read(out, format, "Commitment", "shutdown_sol").size() == 2);
    CHECK(tdi_read(out, format, "LineCommitment", "status_sol").size() == 2);
    // The relaxed values are written as solved: within [0, 1].
    for (const auto& [block, u] :
         tdi_read(out, format, "Commitment", "status_sol"))
    {
      CAPTURE(block);
      CHECK(u >= -1e-9);
      CHECK(u <= 1.0 + 1e-9);
    }
    std::filesystem::remove_all(out);
  }
}

TEST_CASE(  // NOLINT
    "output_dense_integer = false reproduces the sparse output")
{
  if (!tdi_mip_available()) {
    MESSAGE("no MIP solver: skipped");
    return;
  }
  for (const std::string_view partition : {"per_phase", "per_scene"}) {
    CAPTURE(partition);
    const auto dense_dir = test::unique_test_dir("dense_int_on");
    const auto sparse_dir = test::unique_test_dir("dense_int_off");
    tdi_run(tdi_feeder_json(dense_dir, "csv", partition, true));
    tdi_run(tdi_feeder_json(sparse_dir, "csv", partition, false));

    const auto dense = tdi_tree(dense_dir);
    const auto sparse = tdi_tree(sparse_dir);
    REQUIRE(dense.size() == sparse.size());

    int integer_files = 0;
    for (const auto& [rel, bytes] : sparse) {
      CAPTURE(rel);
      const auto it = dense.find(rel);
      REQUIRE(it != dense.end());
      if (!rel.ends_with(".csv")) {
        continue;  // logs / manifests may carry timings
      }
      const bool integer_stream = rel.starts_with("LineCommitment/status_sol")
          || rel.starts_with("Commitment/status_sol")
          || rel.starts_with("Commitment/startup_sol")
          || rel.starts_with("Commitment/shutdown_sol");
      if (integer_stream) {
        ++integer_files;
        // Sparse = dense minus its exact-zero rows (the writer's exact
        // zero rule), compared as tables.
        const auto sparse_rows = tdi_rows(sparse_dir / rel);
        const auto dense_nonzero = tdi_rows(dense_dir / rel)
            | std::views::filter([](const TdiRow& row)
                                 { return row.second != 0.0; })
            | std::ranges::to<std::vector>();
        CHECK(sparse_rows == dense_nonzero);
        CHECK(bytes.size() < it->second.size());
      } else if (rel.contains("_sol_") || rel.contains("_dual_")
                 || rel.contains("_cost_"))
      {
        CHECK(bytes == it->second);
      }
    }
    CHECK(integer_files >= 2);

    std::filesystem::remove_all(dense_dir);
    std::filesystem::remove_all(sparse_dir);
  }
}
