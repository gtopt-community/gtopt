// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// `options.output_dense_continuous` (default true): the `_sol` streams of
// continuous columns and every `_cost` stream carry one row per (scenario,
// stage, block) cell where the variable exists, 0 values included; a cell
// with no LP column has no row.
//
//   1) Option: default, JSON round trip, merge.
//   2) End to end, monolithic and SDDP, two phases, CSV and Parquet,
//      per_phase and per_scene: an idle unit has its 0 rows, a unit whose
//      column `lp_reduction` elides (pmax = 0) has none, an all-zero stream
//      has rows and a file even with `output_write_empty = false`.
//   3) A value stored as 0 after rounding is a 0 row, whatever
//      `output_drop_rounded_zeros` says (that option acts on sparse streams).
//   4) `output_dense_continuous = false` is the former sparse output: the
//      dense file minus its 0 rows; dual files are the same bytes.
//
// Backend neutral: the CSV half also runs without Arrow (native CSV).
// Helpers are prefixed `tdc_` for unity builds.

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>

#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// What one end-to-end run varies.
struct TdcKnobs
{
  std::string_view format {"csv"};
  std::string_view partition {"per_phase"};
  std::string_view method {"monolithic"};
  std::string extra {};  ///< more `options` members, each with its comma
  bool lp_reduction {true};
  double load {50.0};
};

/// One bus, two phases of one stage and two 1 h blocks (blocks 1-2, 3-4),
/// 50 MW load.  g_solar (1 $/MWh) serves it in blocks 1 and 3 and has
/// pmax = 0 in blocks 2 and 4, where g_base (10 $/MWh) takes over; g_idle
/// (50 $/MWh) never runs and nothing is shed.
[[nodiscard]] std::string tdc_json(const std::filesystem::path& out,
                                   const TdcKnobs& k)
{
  std::ostringstream json;
  json << R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_directory": ")"
       << out.generic_string() << R"(",
      "output_format": ")"
       << k.format << R"(",
      "output_partition": ")"
       << k.partition << R"(",
      "output_compression": "uncompressed",
      "method": ")"
       << k.method << R"(",
      "sddp_options": { "max_iterations": 3 },
      )"
       << k.extra << R"(
      "model_options": {
        "use_single_bus": true,
        "use_kirchhoff": false,
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "lp_reduction": )"
       << (k.lp_reduction ? "true" : "false") << R"(
      }
    },
    "simulation": {
      "block_array": [
        { "uid": 1, "duration": 1 }, { "uid": 2, "duration": 1 },
        { "uid": 3, "duration": 1 }, { "uid": 4, "duration": 1 }
      ],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 2 },
        { "uid": 2, "first_block": 2, "count_block": 2 }
      ],
      "phase_array": [
        { "uid": 1, "first_stage": 0, "count_stage": 1 },
        { "uid": 2, "first_stage": 1, "count_stage": 1 }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    },
    "system": {
      "name": "dense_continuous",
      "bus_array": [{ "uid": 1, "name": "b1" }],
      "generator_array": [
        { "uid": 1, "name": "g_base", "bus": "b1", "pmax": 100,
          "gcost": 10, "capacity": 100 },
        { "uid": 2, "name": "g_idle", "bus": "b1", "pmax": 100,
          "gcost": 50, "capacity": 100 },
        { "uid": 3, "name": "g_solar", "bus": "b1",
          "pmax": [[60, 0], [60, 0]], "gcost": 1, "capacity": 60 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d1", "bus": "b1", "lmax": )"
       << k.load << R"( }
      ]
    }
  })";
  return json.str();
}

void tdc_run(const std::filesystem::path& out, const TdcKnobs& knobs)
{
  Planning planning;
  planning.merge(parse_planning_json(tdc_json(out, knobs)));
  PlanningLP planning_lp(std::move(planning));
  REQUIRE(planning_lp.resolve().has_value());
  planning_lp.write_out();
}

/// (uid, block) → value of one stream; a duplicated cell fails.
using TdcCells = std::map<std::pair<int, int>, double>;

[[nodiscard]] double tdc_number(const std::string& text)
{
  double value = 0.0;
  const auto* const first = text.data();
  const auto* const last = std::next(first, std::ssize(text));
  const auto res = std::from_chars(first, last, value);
  REQUIRE(res.ec == std::errc {});
  REQUIRE(res.ptr == last);
  return value;
}

/// CSV shards `<cls>/<stem>_s*.csv` under @p out (either partition).
[[nodiscard]] std::vector<std::filesystem::path> tdc_shards(
    const std::filesystem::path& out,
    std::string_view cls,
    std::string_view stem)
{
  std::vector<std::filesystem::path> files;
  const auto dir = out / cls;
  if (std::filesystem::exists(dir)) {
    const auto prefix = std::string {stem} + "_s";
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
      if (e.path().filename().string().starts_with(prefix)) {
        files.push_back(e.path());
      }
    }
  }
  std::ranges::sort(files);
  return files;
}

[[nodiscard]] TdcCells tdc_read_csv(const std::filesystem::path& out,
                                    std::string_view cls,
                                    std::string_view stem)
{
  TdcCells cells;
  for (const auto& file : tdc_shards(out, cls, stem)) {
    const auto csv = read_csv_strings_file(file);
    REQUIRE(csv.has_value());
    for (std::size_t r = 0; r < csv->rows.size(); ++r) {
      const std::pair key {std::stoi(csv->at(r, "uid")),
                           std::stoi(csv->at(r, "block"))};
      CHECK(cells.emplace(key, tdc_number(csv->at(r, "value"))).second);
    }
  }
  return cells;
}

#if GTOPT_USE_ARROW
[[nodiscard]] TdcCells tdc_read_parquet(const std::filesystem::path& out,
                                        std::string_view cls,
                                        std::string_view stem)
{
  TdcCells cells;
  const auto dataset = out / cls / (std::string {stem} + ".parquet");
  if (!std::filesystem::exists(dataset)) {
    return cells;
  }
  for (const auto& e : std::filesystem::recursive_directory_iterator(dataset)) {
    if (!e.is_regular_file()) {
      continue;
    }
    auto leaf = e.path();
    leaf.replace_extension();
    const auto table = parquet_read_table(leaf);
    REQUIRE(table.has_value());
    const auto uid = (*table)->GetColumnByName("uid");
    const auto block = (*table)->GetColumnByName("block");
    const auto value = (*table)->GetColumnByName("value");
    REQUIRE(uid != nullptr);
    REQUIRE(block != nullptr);
    REQUIRE(value != nullptr);
    const auto at = [](const auto& column, int64_t row)
    {
      for (const auto& chunk : column->chunks()) {
        if (row < chunk->length()) {
          return test_helpers::chunk_value_at(chunk, row);
        }
        row -= chunk->length();
      }
      return -1.0;
    };
    for (int64_t r = 0; r < (*table)->num_rows(); ++r) {
      const std::pair key {static_cast<int>(at(uid, r)),
                           static_cast<int>(at(block, r))};
      CHECK(cells.emplace(key, at(value, r)).second);
    }
  }
  return cells;
}
#endif

[[nodiscard]] TdcCells tdc_read(const std::filesystem::path& out,
                                std::string_view format,
                                std::string_view cls,
                                std::string_view stem)
{
#if GTOPT_USE_ARROW
  if (format == "parquet") {
    return tdc_read_parquet(out, cls, stem);
  }
#endif
  CHECK(format == "csv");
  return tdc_read_csv(out, cls, stem);
}

[[nodiscard]] std::vector<std::string_view> tdc_formats()
{
#if GTOPT_USE_ARROW
  return {"csv", "parquet"};
#else
  return {"csv"};
#endif
}

[[nodiscard]] std::string tdc_slurp(const std::filesystem::path& file)
{
  std::ifstream in(file, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

/// @p got has exactly the cells of @p want, with the same values.
void tdc_check_cells(const TdcCells& got, const TdcCells& want)
{
  CHECK(got.size() == want.size());
  for (const auto& [key, value] : want) {
    CAPTURE(key.first);
    CAPTURE(key.second);
    const auto it = got.find(key);
    REQUIRE(it != got.end());
    CHECK(it->second == doctest::Approx(value));
  }
}

/// Dispatch by (uid, block); the solar cells of blocks 2 and 4 only when
/// their columns exist.
[[nodiscard]] TdcCells tdc_dispatch(bool night_columns)
{
  TdcCells cells;
  for (int block = 1; block <= 4; ++block) {
    const bool sun = block % 2 == 1;
    cells[{1, block}] = sun ? 0.0 : 50.0;
    cells[{2, block}] = 0.0;
    if (sun || night_columns) {
      cells[{3, block}] = sun ? 50.0 : 0.0;
    }
  }
  return cells;
}

}  // namespace

TEST_CASE("output_dense_continuous: default true, JSON, merge")  // NOLINT
{
  CHECK(PlanningOptionsLP {}.output_dense_continuous());
  const auto off =
      parse_planning_json(R"({"options": {"output_dense_continuous": false}})");
  CHECK_FALSE(PlanningOptionsLP {off.options}.output_dense_continuous());
  // Independent of the integer option.
  CHECK(PlanningOptionsLP {off.options}.output_dense_integer());
  const auto back =
      daw::json::from_json<PlanningOptions>(daw::json::to_json(off.options));
  CHECK(back.output_dense_continuous == OptBool {false});

  PlanningOptions base;
  PlanningOptions over;
  over.output_dense_continuous = false;
  base.merge(std::move(over));
  CHECK(base.output_dense_continuous == OptBool {false});
  base.merge(PlanningOptions {});  // unset keeps the value
  CHECK(base.output_dense_continuous == OptBool {false});
}

TEST_CASE(  // NOLINT
    "output_dense_continuous: a 0 row where the column exists, none where "
    "it does not")
{
  for (const auto format : tdc_formats()) {
    for (const std::string_view partition : {"per_phase", "per_scene"}) {
      for (const std::string_view method : {"monolithic", "sddp"}) {
        for (const bool lp_reduction : {true, false}) {
          CAPTURE(format);
          CAPTURE(partition);
          CAPTURE(method);
          CAPTURE(lp_reduction);
          const auto out = test::unique_test_dir("dense_cont");
          tdc_run(out,
                  {
                      .format = format,
                      .partition = partition,
                      .method = method,
                      .extra = R"("output_write_empty": false,)",
                      .lp_reduction = lp_reduction,
                  });

          // The elided solar columns (lp_reduction, pmax = 0) have no row;
          // without the reduction the [0, 0] columns exist: 0 rows.
          tdc_check_cells(tdc_read(out, format, "Generator", "generation_sol"),
                          tdc_dispatch(!lp_reduction));

          // All-zero stream: rows, and so a file, although
          // `output_write_empty = false`.
          tdc_check_cells(tdc_read(out, format, "Demand", "fail_sol"),
                          {
                              {{1, 1}, 0.0},
                              {{1, 2}, 0.0},
                              {{1, 3}, 0.0},
                              {{1, 4}, 0.0},
                          });

          // Reduced costs: the same cells as the dispatch; the marginal
          // unit's is 0.
          const auto rc = tdc_read(out, format, "Generator", "generation_cost");
          CHECK(rc.size() == (lp_reduction ? 10U : 12U));
          REQUIRE(rc.contains({1, 2}));
          CHECK(rc.at({1, 2}) == doctest::Approx(0.0));

          std::filesystem::remove_all(out);
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "output_dense_continuous: a rounded zero is a 0 row, also with "
    "output_drop_rounded_zeros")
{
  // 0.02 MW of load stored with one decimal: every dispatch value is 0.
  struct Case
  {
    std::string_view options;
    std::size_t rows;
  };
  for (const auto& c :
       {
           Case {.options = "", .rows = 10},
           Case {
               .options = R"("output_drop_rounded_zeros": false,)",
               .rows = 10,
           },
           Case {.options = R"("output_dense_continuous": false,)", .rows = 0},
           // The former writer: exact zeros go, rounded ones stay.
           Case {
               .options = R"("output_dense_continuous": false,
                             "output_drop_rounded_zeros": false,)",
               .rows = 4,
           },
       })
  {
    CAPTURE(c.options);
    const auto out = test::unique_test_dir("dense_cont_round");
    tdc_run(
        out,
        {
            .extra = R"("output_round_decimals": 1,)" + std::string {c.options},
            .load = 0.02,
        });
    const auto gen = tdc_read(out, "csv", "Generator", "generation_sol");
    CHECK(gen.size() == c.rows);
    for (const auto& [key, value] : gen) {
      CAPTURE(key.first);
      CAPTURE(key.second);
      CHECK(value == doctest::Approx(0.0));
    }
    std::filesystem::remove_all(out);
  }
}

TEST_CASE(  // NOLINT
    "output_dense_continuous = false: the dense output minus its 0 rows")
{
  for (const std::string_view partition : {"per_phase", "per_scene"}) {
    CAPTURE(partition);
    const auto dense = test::unique_test_dir("dense_cont_on");
    const auto sparse = test::unique_test_dir("dense_cont_off");
    tdc_run(dense, {.partition = partition});
    tdc_run(sparse,
            {
                .partition = partition,
                .extra = R"("output_dense_continuous": false,)",
            });

    const std::vector<std::tuple<std::string_view, std::string_view>> streams {
        {"Generator", "generation_sol"},
        {"Generator", "generation_cost"},
        {"Demand", "load_sol"},
        {"Demand", "fail_sol"},
    };
    std::size_t dropped = 0;
    for (const auto& [cls, stem] : streams) {
      CAPTURE(cls);
      CAPTURE(stem);
      auto want = tdc_read(dense, "csv", cls, stem);
      dropped += std::erase_if(
          want, [](const auto& cell) { return cell.second == 0.0; });
      CHECK(tdc_read(sparse, "csv", cls, stem) == want);
    }
    CHECK(dropped >= 10);  // 6 idle dispatch cells + 4 of fail_sol

    const auto dense_duals = tdc_shards(dense, "Bus", "balance_dual");
    const auto sparse_duals = tdc_shards(sparse, "Bus", "balance_dual");
    REQUIRE_FALSE(dense_duals.empty());
    REQUIRE(dense_duals.size() == sparse_duals.size());
    for (std::size_t i = 0; i < dense_duals.size(); ++i) {
      CHECK(tdc_slurp(dense_duals[i]) == tdc_slurp(sparse_duals[i]));
    }
    std::filesystem::remove_all(dense);
    std::filesystem::remove_all(sparse);
  }
}
