// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_long_index_shared.cpp
 * @brief     The long-input row index: one read per file, shared by every
 *            (scene, phase) cell, identical under both `long_index_build`s
 * @date      2026-12-05
 *
 * Drives the full read_arrow_table -> get_arrow_index -> Schedule::at path
 * from long input files (Parquet and CSV) under
 * `input_options.long_index_build = sorted | incremental`:
 *  - both builds resolve bit-identical values for every (scenario, stage,
 *    block), whatever the row order and with axis columns left out;
 *  - a file is read once per run however many cells use it
 *    (`ArrayIndexBase::long_table_loads()`), also under concurrent cells;
 *  - the shared index holds one entry per input row, independent of the
 *    number of cells; `sorted` releases the scenario / stage / block / uid
 *    columns after indexing, `incremental` keeps the table (legacy);
 *  - missing / extra scenarios, absent uids and empty files behave the
 *    same under both builds.
 * Helpers are prefixed `lis2_` for unity builds.
 */

#include <array>
#include <bit>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <latch>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/arrow_index_cache.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <parquet/arrow/writer.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto lis2_i32(const std::vector<int32_t>& v) -> ArrowArray
{
  arrow::Int32Builder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

[[nodiscard]] auto lis2_f64(const std::vector<double>& v) -> ArrowArray
{
  arrow::DoubleBuilder b;
  REQUIRE(b.AppendValues(v).ok());
  std::shared_ptr<arrow::Array> a;
  REQUIRE(b.Finish(&a).ok());
  return a;
}

/// 3 scenarios x 2 stages; stage 1 has block 1, stage 2 blocks 2 and 3.
[[nodiscard]] auto lis2_simulation() -> Simulation
{
  return Simulation {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1},
              {.uid = Uid {2}, .duration = 2},
              {.uid = Uid {3}, .duration = 3},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 1},
              {.uid = Uid {2}, .first_block = 1, .count_block = 2},
          },
      .scenario_array =
          {
              {.uid = Uid {1}, .probability_factor = 0.5},
              {.uid = Uid {2}, .probability_factor = 0.3},
              {.uid = Uid {3}, .probability_factor = 0.2},
          },
  };
}

/// The (stage, block) cells of `lis2_simulation`.
constexpr std::array<std::pair<int, int>, 3> lis2_cells {{
    {1, 1},
    {2, 2},
    {2, 3},
}};

/// Distinct, non-round value of (uid, scenario, stage, block); scenario 0
/// / block 0 stand for an absent (broadcast) axis.
[[nodiscard]] constexpr auto lis2_value(int u, int s, int t, int b) -> double
{
  return (u * 1000.0) + (s * 100.0) + (t * 10.0) + b + (1.0 / 3.0);
}

struct Lis2Spec
{
  std::vector<int32_t> uids {11, 4, 27};
  std::vector<int32_t> scenarios {1, 2, 3};
  bool with_scenario {true};
  bool with_block {true};
  bool stage_outer {true};  ///< ose2gtopt order: uid, stage, scenario, block
};

/// Long `<cname>/<fname>` table for @p spec.
[[nodiscard]] auto lis2_table(const Lis2Spec& spec) -> ArrowTable
{
  std::vector<int32_t> sc;
  std::vector<int32_t> st;
  std::vector<int32_t> bl;
  std::vector<int32_t> uid;
  std::vector<double> val;
  const auto push = [&](int u, int s, int t, int b)
  {
    if (spec.with_scenario) {
      sc.push_back(s);
    }
    st.push_back(t);
    if (spec.with_block) {
      bl.push_back(b);
    }
    uid.push_back(u);
    val.push_back(
        lis2_value(u, spec.with_scenario ? s : 0, t, spec.with_block ? b : 0));
  };
  const std::vector<int32_t> no_scenario {0};
  const auto& scen = spec.with_scenario ? spec.scenarios : no_scenario;
  for (const auto u : spec.uids) {
    if (spec.stage_outer) {
      for (const int t : {1, 2}) {
        for (const auto s : scen) {
          for (const auto& [ct, cb] : lis2_cells) {
            if (ct == t && (spec.with_block || cb != 3)) {
              push(u, s, t, spec.with_block ? cb : 0);
            }
          }
        }
      }
    } else {
      for (const auto s : scen) {
        for (const auto& [ct, cb] : lis2_cells) {
          if (spec.with_block || cb != 3) {
            push(u, s, ct, spec.with_block ? cb : 0);
          }
        }
      }
    }
  }
  arrow::FieldVector fields;
  arrow::ArrayVector arrays;
  if (spec.with_scenario) {
    fields.push_back(arrow::field("scenario", arrow::int32()));
    arrays.push_back(lis2_i32(sc));
  }
  fields.push_back(arrow::field("stage", arrow::int32()));
  arrays.push_back(lis2_i32(st));
  if (spec.with_block) {
    fields.push_back(arrow::field("block", arrow::int32()));
    arrays.push_back(lis2_i32(bl));
  }
  fields.push_back(arrow::field("uid", arrow::int32()));
  arrays.push_back(lis2_i32(uid));
  fields.push_back(arrow::field("value", arrow::float64()));
  arrays.push_back(lis2_f64(val));
  return arrow::Table::Make(arrow::schema(fields), arrays);
}

/// Write @p table as `<dir>/<cname>/<fname>.{parquet,csv}`.
void lis2_write(const std::filesystem::path& dir,
                std::string_view cname,
                std::string_view fname,
                const ArrowTable& table,
                DataFormat format)
{
  const auto cdir = dir / cname;
  std::filesystem::create_directories(cdir);
  if (format == DataFormat::csv) {
    const auto text = table_to_csv(*table, /*quote_text=*/false);
    REQUIRE(text.has_value());
    std::ofstream out((cdir / fname).string() + ".csv", std::ios::binary);
    out << text.value_or(std::string {});
    REQUIRE(out.good());
    return;
  }
  const auto path = (cdir / fname).string() + ".parquet";
  auto ostream = arrow::io::FileOutputStream::Open(path);
  REQUIRE(ostream.ok());
  // Small row groups: several chunks, so the single-chunk collapse runs.
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), ostream.ValueOrDie(), 4)
              .ok());
  REQUIRE(ostream.ValueOrDie()->Close().ok());
}

[[nodiscard]] auto lis2_options(const std::filesystem::path& dir,
                                DataFormat format,
                                LongIndexBuild build) -> PlanningOptionsLP
{
  PlanningOptions opts;
  opts.input_directory = dir.string();
  opts.input_format = format;
  opts.input_options.long_index_build = build;
  // Holes (a missing scenario) are part of the scenarios under test.
  opts.input_options.missing_rows = MissingRowsPolicy::zero;
  return PlanningOptionsLP {opts};
}

/// Every value of uid @p u, (scenario, stage, block)-major, read through
/// an STB schedule of one cell.
[[nodiscard]] auto lis2_read_all(const InputContext& ic, int u)
    -> std::vector<double>
{
  const STBRealFieldSched fsched {std::string {"inflow"}};
  const STBRealSched sched {ic, "TestFlow", Id {Uid {u}, "inflow"}, fsched};
  std::vector<double> out;
  for (const int s : {1, 2, 3}) {
    for (const auto& [t, b] : lis2_cells) {
      out.push_back(sched.at(
          make_uid<Scenario>(s), make_uid<Stage>(t), make_uid<Block>(b)));
    }
  }
  return out;
}

/// Bitwise equality of two double vectors (the "same LP coefficient"
/// guarantee: not approximately, exactly).
[[nodiscard]] auto lis2_bits(const std::vector<double>& v)
    -> std::vector<std::uint64_t>
{
  std::vector<std::uint64_t> out;
  out.reserve(v.size());
  for (const auto x : v) {
    out.push_back(std::bit_cast<std::uint64_t>(x));
  }
  return out;
}

/// The per-arity (array_map, table_map) of the STB arity.
[[nodiscard]] auto lis2_stb_maps(const SimulationLP& sim) -> const auto&
{
  const auto* cache = sim.arrow_index_cache_peek();
  REQUIRE(cache != nullptr);
  return std::get<
      UidTraits::array_table_vector_uid_idx_t<ScenarioUid, StageUid, BlockUid>>(
      cache->maps);
}

/// Index entries held by the shared cache (distinct submaps only): the
/// "bytes held by the index" proxy, entries x (key + row).
[[nodiscard]] auto lis2_index_entries(const SimulationLP& sim) -> std::size_t
{
  const auto& [array_map, table_map, vector_idx] = lis2_stb_maps(sim);
  std::set<const void*> seen;
  std::size_t n = 0;
  for (const auto& [key, entry] : array_map) {
    const auto& submap = std::get<1>(entry);
    if (submap && seen.insert(submap.get()).second) {
      n += submap->size();
    }
  }
  return n;
}

/// Cached tables still holding their columns (0 once `sorted` released).
[[nodiscard]] auto lis2_live_tables(const SimulationLP& sim) -> std::size_t
{
  const auto& [array_map, table_map, vector_idx] = lis2_stb_maps(sim);
  std::size_t n = 0;
  for (const auto& [key, entry] : table_map) {
    if (std::get<0>(entry)) {
      ++n;
    }
  }
  return n;
}

constexpr std::array lis2_builds {
    LongIndexBuild::sorted,
    LongIndexBuild::incremental,
};
constexpr std::array lis2_formats {
    DataFormat::parquet,
    DataFormat::csv,
};

}  // namespace

TEST_CASE(  // NOLINT
    "shared long index - sorted and incremental resolve bit-identical values")
{
  const System sys;
  for (const auto format : lis2_formats) {
    CAPTURE(static_cast<int>(format));
    for (const bool with_scenario : {true, false}) {
      for (const bool with_block : {true, false}) {
        for (const bool stage_outer : {true, false}) {
          CAPTURE(with_scenario);
          CAPTURE(with_block);
          CAPTURE(stage_outer);
          const Lis2Spec spec {
              .with_scenario = with_scenario,
              .with_block = with_block,
              .stage_outer = stage_outer,
          };
          const auto dir = gtopt::test::unique_test_dir("lis2_bitwise");
          lis2_write(dir, "TestFlow", "inflow", lis2_table(spec), format);

          std::vector<std::vector<std::uint64_t>> per_build;
          for (const auto build : lis2_builds) {
            const auto options = lis2_options(dir, format, build);
            const auto sim_data = lis2_simulation();
            SimulationLP simulation {sim_data, options};
            SystemLP system {sys, simulation};
            const SystemContext sc {simulation, system};
            const InputContext ic {sc};
            std::vector<double> all;
            for (const auto u : spec.uids) {
              const auto vals = lis2_read_all(ic, u);
              // Oracle: the value written for the cell (broadcast axes
              // read the axis-less row).
              std::size_t k = 0;
              for (const int s : {1, 2, 3}) {
                for (const auto& [t, b] : lis2_cells) {
                  const auto want = lis2_value(
                      u, with_scenario ? s : 0, t, with_block ? b : 0);
                  CHECK(std::bit_cast<std::uint64_t>(vals[k])
                        == std::bit_cast<std::uint64_t>(want));
                  ++k;
                }
              }
              all.insert(all.end(), vals.begin(), vals.end());
            }
            per_build.push_back(lis2_bits(all));
          }
          REQUIRE(per_build.size() == 2);
          CHECK(per_build[0] == per_build[1]);
          std::filesystem::remove_all(dir);
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "shared long index - one read per file across many cells")
{
  const System sys;
  const Lis2Spec spec {};
  for (const auto format : lis2_formats) {
    for (const auto build : lis2_builds) {
      CAPTURE(static_cast<int>(format));
      CAPTURE(static_cast<int>(build));
      const auto dir = gtopt::test::unique_test_dir("lis2_once");
      lis2_write(dir, "TestFlow", "inflow", lis2_table(spec), format);
      const auto options = lis2_options(dir, format, build);
      const auto sim_data = lis2_simulation();
      SimulationLP simulation {sim_data, options};

      const auto loads0 = ArrayIndexBase::long_table_loads();
      std::vector<std::vector<std::uint64_t>> per_cell;
      constexpr int num_cells = 6;
      for (int cell = 0; cell < num_cells; ++cell) {
        // One SystemLP + context per cell, as the per-(scene, phase)
        // builds do; all share `simulation` and so its index cache.
        SystemLP system {sys, simulation};
        const SystemContext sc {simulation, system};
        const InputContext ic {sc};
        std::vector<double> all;
        for (const auto u : spec.uids) {
          const auto vals = lis2_read_all(ic, u);
          all.insert(all.end(), vals.begin(), vals.end());
        }
        per_cell.push_back(lis2_bits(all));
      }
      CHECK(ArrayIndexBase::long_table_loads() - loads0 == 1);
      for (const auto& cell : per_cell) {
        CHECK(cell == per_cell.front());
      }
      std::filesystem::remove_all(dir);
    }
  }
}

TEST_CASE(  // NOLINT
    "shared long index - index size is independent of the number of cells")
{
  const System sys;
  const Lis2Spec spec {};
  const auto table = lis2_table(spec);
  const auto rows = static_cast<std::size_t>(table->num_rows());
  for (const auto build : lis2_builds) {
    CAPTURE(static_cast<int>(build));
    const auto dir = gtopt::test::unique_test_dir("lis2_bytes");
    lis2_write(dir, "TestFlow", "inflow", table, DataFormat::parquet);
    const auto options = lis2_options(dir, DataFormat::parquet, build);
    const auto sim_data = lis2_simulation();
    SimulationLP simulation {sim_data, options};

    std::vector<std::size_t> entries_after;
    for (int cell = 0; cell < 4; ++cell) {
      SystemLP system {sys, simulation};
      const SystemContext sc {simulation, system};
      const InputContext ic {sc};
      for (const auto u : spec.uids) {
        std::ignore = lis2_read_all(ic, u);
      }
      entries_after.push_back(lis2_index_entries(simulation));
    }
    // One entry per input row, after the first cell and after the fourth.
    for (const auto n : entries_after) {
      CHECK(n == rows);
    }
    // `sorted` drops the scenario / stage / block / uid columns once every
    // uid is indexed; `incremental` keeps the whole table (legacy).
    CHECK(lis2_live_tables(simulation)
          == (build == LongIndexBuild::sorted ? 0U : 1U));
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE(  // NOLINT
    "shared long index - concurrent cells read once and agree")
{
  const System sys;
  const Lis2Spec spec {};
  for (const auto build : lis2_builds) {
    CAPTURE(static_cast<int>(build));
    const auto dir = gtopt::test::unique_test_dir("lis2_threads");
    lis2_write(
        dir, "TestFlow", "inflow", lis2_table(spec), DataFormat::parquet);
    const auto options = lis2_options(dir, DataFormat::parquet, build);
    const auto sim_data = lis2_simulation();
    SimulationLP simulation {sim_data, options};

    constexpr int num_threads = 8;
    const auto loads0 = ArrayIndexBase::long_table_loads();
    std::vector<std::vector<double>> results(num_threads);
    std::vector<std::string> errors(num_threads);
    std::latch start {num_threads};
    {
      std::vector<std::jthread> threads;
      threads.reserve(num_threads);
      for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back(
            [&, t]
            {
              // All threads start together, so the first loads race.
              start.arrive_and_wait();
              try {
                // Each thread is one (scene, phase) cell build.
                SystemLP system {sys, simulation};
                const SystemContext sc {simulation, system};
                const InputContext ic {sc};
                for (int rep = 0; rep < 3; ++rep) {
                  for (const auto u : spec.uids) {
                    const auto vals = lis2_read_all(ic, u);
                    if (rep == 0) {
                      results[static_cast<std::size_t>(t)].insert(
                          results[static_cast<std::size_t>(t)].end(),
                          vals.begin(),
                          vals.end());
                    }
                  }
                }
              } catch (const std::exception& e) {
                errors[static_cast<std::size_t>(t)] = e.what();
              }
            });
      }
    }
    for (const auto& e : errors) {
      CHECK(e.empty());
    }
    CHECK(ArrayIndexBase::long_table_loads() - loads0 == 1);
    for (const auto& r : results) {
      CHECK(lis2_bits(r) == lis2_bits(results.front()));
    }
    CHECK(lis2_index_entries(simulation)
          == static_cast<std::size_t>(lis2_table(spec)->num_rows()));
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE(  // NOLINT
    "shared long index - missing and extra scenarios, absent uids")
{
  const System sys;
  // Scenario 2 absent from the file (its cells read 0, the long-format
  // zero-drop rule), scenario 9 present but not simulated (ignored).
  const Lis2Spec spec {
      .uids = {5, 6},
      .scenarios = {1, 3, 9},
  };
  for (const auto format : lis2_formats) {
    std::vector<std::vector<std::uint64_t>> per_build;
    for (const auto build : lis2_builds) {
      CAPTURE(static_cast<int>(format));
      CAPTURE(static_cast<int>(build));
      const auto dir = gtopt::test::unique_test_dir("lis2_scen");
      lis2_write(dir, "TestFlow", "inflow", lis2_table(spec), format);
      const auto options = lis2_options(dir, format, build);
      const auto sim_data = lis2_simulation();
      SimulationLP simulation {sim_data, options};
      SystemLP system {sys, simulation};
      const SystemContext sc {simulation, system};
      const InputContext ic {sc};

      std::vector<double> all;
      for (const auto u : spec.uids) {
        const auto vals = lis2_read_all(ic, u);
        std::size_t k = 0;
        for (const int s : {1, 2, 3}) {
          for (const auto& [t, b] : lis2_cells) {
            const auto want = s == 2 ? 0.0 : lis2_value(u, s, t, b);
            CHECK(std::bit_cast<std::uint64_t>(vals[k])
                  == std::bit_cast<std::uint64_t>(want));
            ++k;
          }
        }
        all.insert(all.end(), vals.begin(), vals.end());
      }
      per_build.push_back(lis2_bits(all));

      // A uid without rows is an error naming the element, every time it
      // is asked for (under `sorted` the second ask finds the released
      // table instead of re-scanning the file).
      const STBRealFieldSched fsched {std::string {"inflow"}};
      for (int ask = 0; ask < 2; ++ask) {
        CHECK_THROWS_WITH_AS(
            (STBRealSched {ic, "TestFlow", Id {Uid {77}, "absent"}, fsched}),
            doctest::Contains("Can't find element 'absent:77'"),
            std::runtime_error);
      }
      // ... and the known uids still resolve afterwards.
      CHECK(lis2_bits(lis2_read_all(ic, 5))
            == lis2_bits(std::vector<double>(all.begin(), all.begin() + 9)));
      std::filesystem::remove_all(dir);
    }
    CHECK(per_build[0] == per_build[1]);
  }
}

TEST_CASE("shared long index - empty long file")  // NOLINT
{
  const System sys;
  Lis2Spec spec {};
  spec.uids.clear();
  const auto table = lis2_table(spec);
  REQUIRE(table->num_rows() == 0);
  for (const auto build : lis2_builds) {
    CAPTURE(static_cast<int>(build));
    const auto dir = gtopt::test::unique_test_dir("lis2_empty");
    lis2_write(dir, "TestFlow", "inflow", table, DataFormat::parquet);
    const auto options = lis2_options(dir, DataFormat::parquet, build);
    const auto sim_data = lis2_simulation();
    SimulationLP simulation {sim_data, options};
    SystemLP system {sys, simulation};
    const SystemContext sc {simulation, system};
    const InputContext ic {sc};
    const STBRealFieldSched fsched {std::string {"inflow"}};
    CHECK_THROWS_WITH_AS(
        (STBRealSched {ic, "TestFlow", Id {Uid {1}, "f1"}, fsched}),
        doctest::Contains("Can't find element 'f1:1'"),
        std::runtime_error);
    std::filesystem::remove_all(dir);
  }
}
