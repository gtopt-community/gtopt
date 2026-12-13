// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_array_index_lock.cpp
 * @brief     Invariants of the shared arrow input-index cache under the two
 *            `ArrayIndexLockMode`s: `shared` (cache hits under a shared lock,
 *            scalar schedules under none) must resolve exactly what the
 *            legacy `exclusive` mode resolves, populate the cache the same
 *            way, and stay correct when many threads build schedules at once
 *            (run this file under ThreadSanitizer).
 *
 * Helpers are prefixed `ail_` so unity builds do not collide.
 */

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <latch>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_index_cache.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/stage_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <parquet/arrow/writer.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Restores the process-wide lock mode on scope exit.
class AilModeGuard
{
public:
  explicit AilModeGuard(ArrayIndexLockMode mode) noexcept
      : m_saved_(array_index_lock_mode())
  {
    set_array_index_lock_mode(mode);
  }
  ~AilModeGuard() { set_array_index_lock_mode(m_saved_); }
  AilModeGuard(const AilModeGuard&) = delete;
  AilModeGuard& operator=(const AilModeGuard&) = delete;
  AilModeGuard(AilModeGuard&&) = delete;
  AilModeGuard& operator=(AilModeGuard&&) = delete;

private:
  ArrayIndexLockMode m_saved_;
};

/// Long-layout stage table `<input>/<class>/<field>.parquet`:
/// rows (stage, uid, value).
void ail_write_stage_table(const std::filesystem::path& input_dir,
                           std::string_view class_name,
                           std::string_view field_name,
                           const std::vector<int32_t>& stages,
                           const std::vector<int32_t>& uids,
                           const std::vector<double>& values)
{
  const auto i32 = [](const std::vector<int32_t>& v)
  {
    arrow::Int32Builder b;
    REQUIRE(b.AppendValues(v).ok());
    std::shared_ptr<arrow::Array> a;
    REQUIRE(b.Finish(&a).ok());
    return a;
  };
  arrow::DoubleBuilder vb;
  REQUIRE(vb.AppendValues(values).ok());
  std::shared_ptr<arrow::Array> value_array;
  REQUIRE(vb.Finish(&value_array).ok());

  const auto dir = input_dir / class_name;
  std::filesystem::create_directories(dir);
  const auto table =
      arrow::Table::Make(arrow::schema({
                             arrow::field("stage", arrow::int32()),
                             arrow::field("uid", arrow::int32()),
                             arrow::field("value", arrow::float64()),
                         }),
                         {i32(stages), i32(uids), value_array});
  auto ostream = arrow::io::FileOutputStream::Open((dir / field_name).string()
                                                   + ".parquet");
  REQUIRE(ostream.ok());
  REQUIRE(parquet::arrow::WriteTable(
              *table, arrow::default_memory_pool(), ostream.ValueOrDie(), 1024)
              .ok());
  REQUIRE(ostream.ValueOrDie()->Close().ok());
}

/// 1 scenario x 2 stages x (1 + 2) blocks.
[[nodiscard]] Simulation ail_make_simulation()
{
  return Simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
              {
                  .uid = Uid {2},
                  .duration = 2,
              },
              {
                  .uid = Uid {3},
                  .duration = 3,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
              {
                  .uid = Uid {2},
                  .first_block = 1,
                  .count_block = 2,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
                  .probability_factor = 1.0,
              },
          },
  };
}

constexpr int ail_num_uids = 6;

/// Value stored for (uid, stage) in the `cap` table.
[[nodiscard]] constexpr double ail_cap_value(int uid, int stage) noexcept
{
  return (100.0 * uid) + stage;
}

/// Scratch input dir holding `AilGen/cap.parquet` for `ail_num_uids` uids.
struct AilInput
{
  std::filesystem::path root {gtopt::test::unique_test_dir("ail_input")};
  std::filesystem::path input_dir {root / "input"};

  AilInput()
  {
    std::vector<int32_t> stages;
    std::vector<int32_t> uids;
    std::vector<double> values;
    for (int uid = 1; uid <= ail_num_uids; ++uid) {
      for (int stage = 1; stage <= 2; ++stage) {
        stages.push_back(stage);
        uids.push_back(uid);
        values.push_back(ail_cap_value(uid, stage));
      }
    }
    ail_write_stage_table(input_dir, "AilGen", "cap", stages, uids, values);
  }
  ~AilInput()
  {
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
  AilInput(const AilInput&) = delete;
  AilInput& operator=(const AilInput&) = delete;
  AilInput(AilInput&&) = delete;
  AilInput& operator=(AilInput&&) = delete;
};

/// SimulationLP + contexts over an `AilInput`.
struct AilContext
{
  Simulation sim {ail_make_simulation()};
  PlanningOptionsLP options;
  SimulationLP simulation;
  System sys {};
  SystemLP system;
  SystemContext sc;
  InputContext ic;

  explicit AilContext(const AilInput& input)
      : options(PlanningOptions {
            .input_directory = input.input_dir.string(),
        })
      , simulation(sim, options)
      , system(sys, simulation)
      , sc(simulation, system)
      , ic(sc)
  {
  }

  /// Entries of the stage-indexed (T) array map, or 0 when no cache yet.
  [[nodiscard]] std::size_t stage_array_entries() const
  {
    const auto* const cache = simulation.arrow_index_cache_peek();
    if (cache == nullptr) {
      return 0;
    }
    return std::get<0>(std::get<3>(cache->maps)).size();
  }

  /// Tables loaded for the stage-indexed (T) readers.
  [[nodiscard]] std::size_t stage_tables() const
  {
    const auto* const cache = simulation.arrow_index_cache_peek();
    if (cache == nullptr) {
      return 0;
    }
    return std::get<1>(std::get<3>(cache->maps)).size();
  }
};

/// Resolve the file schedule of `uid` and check both stage values.
void ail_check_file_sched(const AilContext& ctx, int uid)
{
  const TRealFieldSched fsched {std::string("cap")};
  const TRealSched sched {ctx.ic, "AilGen", Id {Uid {uid}, "g"}, fsched};
  CHECK(sched.at(make_uid<Stage>(1)) == doctest::Approx(ail_cap_value(uid, 1)));
  CHECK(sched.at(make_uid<Stage>(2)) == doctest::Approx(ail_cap_value(uid, 2)));
}

}  // namespace

TEST_CASE("ArrayIndexLockMode — default and override")  // NOLINT
{
  const auto saved = array_index_lock_mode();
  {
    const AilModeGuard guard {ArrayIndexLockMode::exclusive};
    CHECK(array_index_lock_mode() == ArrayIndexLockMode::exclusive);
    {
      const AilModeGuard inner {ArrayIndexLockMode::shared};
      CHECK(array_index_lock_mode() == ArrayIndexLockMode::shared);
    }
    CHECK(array_index_lock_mode() == ArrayIndexLockMode::exclusive);
  }
  CHECK(array_index_lock_mode() == saved);
}

TEST_CASE("array index — file schedule, same values in both modes")  // NOLINT
{
  const AilInput input;
  for (const auto mode :
       {ArrayIndexLockMode::shared, ArrayIndexLockMode::exclusive})
  {
    CAPTURE(static_cast<int>(mode));
    const AilModeGuard guard {mode};
    const AilContext ctx {input};
    CHECK(ctx.stage_tables() == 0);

    // First access: a miss, loads the table and indexes every uid in it.
    ail_check_file_sched(ctx, 3);
    CHECK(ctx.stage_tables() == 1);
    CHECK(ctx.stage_array_entries() == ail_num_uids);

    // Every later access is a hit: same values, nothing added.
    for (int rep = 0; rep < 3; ++rep) {
      for (int uid = 1; uid <= ail_num_uids; ++uid) {
        ail_check_file_sched(ctx, uid);
      }
    }
    CHECK(ctx.stage_tables() == 1);
    CHECK(ctx.stage_array_entries() == ail_num_uids);
  }
}

TEST_CASE("array index — scalar schedule touches no shared state")  // NOLINT
{
  const AilInput input;

  SUBCASE("shared mode: the cache is not even created")
  {
    const AilModeGuard guard {ArrayIndexLockMode::shared};
    const AilContext ctx {input};
    const TRealFieldSched fsched {7.25};
    const TRealSched sched {ctx.ic, "AilGen", Id {Uid {1}, "g"}, fsched};
    CHECK(sched.at(make_uid<Stage>(1)) == doctest::Approx(7.25));
    CHECK(sched.at(make_uid<Stage>(2)) == doctest::Approx(7.25));
    CHECK(ctx.simulation.arrow_index_cache_peek() == nullptr);
  }

  SUBCASE("exclusive mode: same value")
  {
    const AilModeGuard guard {ArrayIndexLockMode::exclusive};
    const AilContext ctx {input};
    const TRealFieldSched fsched {7.25};
    const TRealSched sched {ctx.ic, "AilGen", Id {Uid {1}, "g"}, fsched};
    CHECK(sched.at(make_uid<Stage>(1)) == doctest::Approx(7.25));
    CHECK(sched.at(make_uid<Stage>(2)) == doctest::Approx(7.25));
    CHECK(ctx.stage_array_entries() == 0);
  }
}

TEST_CASE("array index — vector schedule, same values in both modes")  // NOLINT
{
  const AilInput input;
  for (const auto mode :
       {ArrayIndexLockMode::shared, ArrayIndexLockMode::exclusive})
  {
    CAPTURE(static_cast<int>(mode));
    const AilModeGuard guard {mode};
    const AilContext ctx {input};
    const TRealFieldSched fsched {std::vector<Real> {11.0, 22.0}};
    // The first construction builds the shared (Stage) vector index, the
    // following ones reuse it.
    for (int rep = 0; rep < 3; ++rep) {
      const TRealSched sched {ctx.ic, "AilGen", Id {Uid {1}, "g"}, fsched};
      CHECK(sched.at(make_uid<Stage>(1)) == doctest::Approx(11.0));
      CHECK(sched.at(make_uid<Stage>(2)) == doctest::Approx(22.0));
    }
    // A vector schedule never loads a table.
    CHECK(ctx.stage_tables() == 0);
  }
}

TEST_CASE(
    "array index — `#uid` reference resolves the named element")  // NOLINT
{
  const AilInput input;
  for (const auto mode :
       {ArrayIndexLockMode::shared, ArrayIndexLockMode::exclusive})
  {
    CAPTURE(static_cast<int>(mode));
    const AilModeGuard guard {mode};
    const AilContext ctx {input};
    // Element 99 has no rows of its own: `cap#4` reads element 4's.
    const TRealFieldSched fsched {std::string("cap#4")};
    for (int rep = 0; rep < 2; ++rep) {  // miss, then hit
      const TRealSched sched {ctx.ic, "AilGen", Id {Uid {99}, "g"}, fsched};
      CHECK(sched.at(make_uid<Stage>(1))
            == doctest::Approx(ail_cap_value(4, 1)));
      CHECK(sched.at(make_uid<Stage>(2))
            == doctest::Approx(ail_cap_value(4, 2)));
    }
    CHECK(ctx.stage_array_entries() == ail_num_uids);
  }
}

TEST_CASE("array index — a uid absent from the table always throws")  // NOLINT
{
  const AilInput input;
  for (const auto mode :
       {ArrayIndexLockMode::shared, ArrayIndexLockMode::exclusive})
  {
    CAPTURE(static_cast<int>(mode));
    const AilModeGuard guard {mode};
    const AilContext ctx {input};
    const TRealFieldSched fsched {std::string("cap")};
    const auto build = [&]
    {
      const TRealSched sched {ctx.ic, "AilGen", Id {Uid {4242}, "g"}, fsched};
      return sched.at(make_uid<Stage>(1));
    };
    // Cold (table not loaded) and warm (table loaded, uid still absent).
    CHECK_THROWS_AS(std::ignore = build(), std::runtime_error);
    CHECK_THROWS_AS(std::ignore = build(), std::runtime_error);
    // The failed lookups did not disturb the entries of the real uids.
    ail_check_file_sched(ctx, 2);
    CHECK(ctx.stage_array_entries() == ail_num_uids);
  }
}

TEST_CASE("array index — concurrent builds from a cold cache")  // NOLINT
{
  // Every thread starts at once against an empty cache and mixes the three
  // schedule kinds.  Exactly one table load must happen, every lookup must
  // resolve the right value, and the cache must end with one entry per uid.
  const AilInput input;
  constexpr int num_threads = 8;
  constexpr int rounds = 200;

  for (const auto mode :
       {ArrayIndexLockMode::shared, ArrayIndexLockMode::exclusive})
  {
    CAPTURE(static_cast<int>(mode));
    const AilModeGuard guard {mode};
    const AilContext ctx {input};

    std::latch start {1};
    std::vector<std::size_t> mismatches(num_threads, 0);
    {
      std::vector<std::jthread> threads;
      threads.reserve(num_threads);
      for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back(
            [&, t]
            {
              const TRealFieldSched file_sched {std::string("cap")};
              const TRealFieldSched scalar_sched {3.5};
              const TRealFieldSched vector_sched {
                  std::vector<Real> {11.0, 22.0},
              };
              std::size_t bad = 0;
              start.wait();
              for (int r = 0; r < rounds; ++r) {
                const int uid = 1 + ((t + r) % ail_num_uids);
                const Id id {Uid {uid}, "g"};
                const TRealSched f {ctx.ic, "AilGen", id, file_sched};
                const TRealSched s {ctx.ic, "AilGen", id, scalar_sched};
                const TRealSched v {ctx.ic, "AilGen", id, vector_sched};
                for (int stage = 1; stage <= 2; ++stage) {
                  const auto st = make_uid<Stage>(stage);
                  if (f.at(st) != ail_cap_value(uid, stage)) {
                    ++bad;
                  }
                  if (s.at(st) != 3.5) {
                    ++bad;
                  }
                  if (v.at(st) != 11.0 * stage) {
                    ++bad;
                  }
                }
              }
              mismatches[static_cast<std::size_t>(t)] = bad;
            });
      }
      start.count_down();
    }  // jthreads join here

    for (const auto bad : mismatches) {
      CHECK(bad == 0);
    }
    CHECK(ctx.stage_tables() == 1);
    CHECK(ctx.stage_array_entries() == ail_num_uids);
  }
}
