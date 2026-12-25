// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial

/**
 * @file      test_aperture_cache_advanced.hpp
 * @brief     Advanced tests for ApertureDataCache: multi-stage, bulk loading
 * @date      2026-03-22
 */

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/aperture_data_cache.hpp>

#include "aperture_data_cache.hpp"

using namespace gtopt;
using aperture_test_helpers::TmpDir;
using aperture_test_helpers::write_test_parquet;

namespace
{

using namespace gtopt;

TEST_CASE("ApertureDataCache multi-stage multi-block lookup")  // NOLINT
{
  using namespace gtopt;

  const TmpDir tmp("test_aperture_cache_multistage");

  // 3 stages × 2 blocks × 2 scenarios
  write_test_parquet(tmp.path / "Flow" / "RIVER1.parquet",
                     {
                         0,
                         0,
                         1,
                         1,
                         2,
                         2,
                     },
                     {
                         0,
                         1,
                         0,
                         1,
                         0,
                         1,
                     },
                     {
                         {
                             1,
                             {
                                 10.0,
                                 11.0,
                                 20.0,
                                 21.0,
                                 30.0,
                                 31.0,
                             },
                         },
                         {
                             2,
                             {
                                 110.0,
                                 111.0,
                                 120.0,
                                 121.0,
                                 130.0,
                                 131.0,
                             },
                         },
                     });

  const ApertureDataCache cache(tmp.path);
  CHECK_FALSE(cache.empty());

  // Spot-check various (scenario, stage, block) combinations
  CHECK(cache
            .lookup("Flow",
                    "RIVER1",
                    make_uid<Scenario>(1),
                    make_uid<Stage>(0),
                    make_uid<Block>(0))
            .value_or(0.0)
        == doctest::Approx(10.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER1",
                    make_uid<Scenario>(1),
                    make_uid<Stage>(1),
                    make_uid<Block>(1))
            .value_or(0.0)
        == doctest::Approx(21.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER1",
                    make_uid<Scenario>(2),
                    make_uid<Stage>(2),
                    make_uid<Block>(0))
            .value_or(0.0)
        == doctest::Approx(130.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER1",
                    make_uid<Scenario>(2),
                    make_uid<Stage>(2),
                    make_uid<Block>(1))
            .value_or(0.0)
        == doctest::Approx(131.0));
}

TEST_CASE("ApertureDataCache many scenarios bulk loading")  // NOLINT
{
  using namespace gtopt;

  const TmpDir tmp("test_aperture_cache_bulk");

  // 10 scenarios × 5 stages × 2 blocks = 100 entries per element
  std::vector<int32_t> stages;
  std::vector<int32_t> blocks;
  for (int s = 0; s < 5; ++s) {
    for (int b = 0; b < 2; ++b) {
      stages.push_back(s);
      blocks.push_back(b);
    }
  }

  std::vector<std::pair<int, std::vector<double>>> uid_cols;
  for (int sc = 1; sc <= 10; ++sc) {
    std::vector<double> values;
    for (int s = 0; s < 5; ++s) {
      for (int b = 0; b < 2; ++b) {
        // Unique value: sc * 1000 + s * 10 + b
        values.push_back(static_cast<double>((sc * 1000) + (s * 10) + b));
      }
    }
    uid_cols.emplace_back(sc, std::move(values));
  }

  write_test_parquet(
      tmp.path / "Generator" / "GEN_BIG.parquet", stages, blocks, uid_cols);

  const ApertureDataCache cache(tmp.path);
  CHECK_FALSE(cache.empty());

  SUBCASE("scenario_uids has all 10")
  {
    const auto uids = cache.scenario_uids();
    CHECK(uids.size() == 10);
  }

  SUBCASE("spot-check first scenario")
  {
    // sc=1, s=0, b=0 → 1000
    CHECK(cache
              .lookup("Generator",
                      "GEN_BIG",
                      make_uid<Scenario>(1),
                      make_uid<Stage>(0),
                      make_uid<Block>(0))
              .value_or(0.0)
          == doctest::Approx(1000.0));
  }

  SUBCASE("spot-check last scenario last entry")
  {
    // sc=10, s=4, b=1 → 10041
    CHECK(cache
              .lookup("Generator",
                      "GEN_BIG",
                      make_uid<Scenario>(10),
                      make_uid<Stage>(4),
                      make_uid<Block>(1))
              .value_or(0.0)
          == doctest::Approx(10041.0));
  }

  SUBCASE("spot-check middle entry")
  {
    // sc=5, s=2, b=1 → 5021
    CHECK(cache
              .lookup("Generator",
                      "GEN_BIG",
                      make_uid<Scenario>(5),
                      make_uid<Stage>(2),
                      make_uid<Block>(1))
              .value_or(0.0)
          == doctest::Approx(5021.0));
  }
}

TEST_CASE("ApertureDataCache multiple elements in same class")  // NOLINT
{
  using namespace gtopt;

  const TmpDir tmp("test_aperture_cache_multi_elem");

  write_test_parquet(tmp.path / "Flow" / "RIVER_A.parquet",
                     {
                         0,
                     },
                     {
                         0,
                     },
                     {
                         {
                             1,
                             {
                                 100.0,
                             },
                         },
                     });

  write_test_parquet(tmp.path / "Flow" / "RIVER_B.parquet",
                     {
                         0,
                     },
                     {
                         0,
                     },
                     {
                         {
                             1,
                             {
                                 200.0,
                             },
                         },
                     });

  write_test_parquet(tmp.path / "Flow" / "RIVER_C.parquet",
                     {
                         0,
                     },
                     {
                         0,
                     },
                     {
                         {
                             1,
                             {
                                 300.0,
                             },
                         },
                     });

  const ApertureDataCache cache(tmp.path);
  CHECK_FALSE(cache.empty());

  CHECK(cache
            .lookup("Flow",
                    "RIVER_A",
                    make_uid<Scenario>(1),
                    make_uid<Stage>(0),
                    make_uid<Block>(0))
            .value_or(0.0)
        == doctest::Approx(100.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER_B",
                    make_uid<Scenario>(1),
                    make_uid<Stage>(0),
                    make_uid<Block>(0))
            .value_or(0.0)
        == doctest::Approx(200.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER_C",
                    make_uid<Scenario>(1),
                    make_uid<Stage>(0),
                    make_uid<Block>(0))
            .value_or(0.0)
        == doctest::Approx(300.0));

  // Cross-element lookup should fail
  CHECK_FALSE(cache
                  .lookup("Flow",
                          "RIVER_A",
                          make_uid<Scenario>(1),
                          make_uid<Stage>(0),
                          make_uid<Block>(1))
                  .has_value());
}

}  // namespace

// ---------------------------------------------------------------------------
// LONG-layout aperture file (stage, block, uid, value — the shape plp2gtopt
// emits): must load via the long-direct fast path (no wide pivot) and
// resolve per-(scenario, stage, block) lookups exactly like the wide shape.
// ---------------------------------------------------------------------------
TEST_CASE("ApertureDataCache long-layout file loads via direct path")  // NOLINT
{
  using namespace gtopt;
  using aperture_test_helpers::write_test_parquet_long;

  const TmpDir tmp("test_aperture_cache_long_direct");

  // 2 stages × 2 blocks × 2 scenarios, fully dense: 8 long rows.
  write_test_parquet_long(tmp.path / "Flow" / "RIVER_L.parquet",
                          {0, 0, 1, 1, 0, 0, 1, 1},  // stage
                          {0, 1, 0, 1, 0, 1, 0, 1},  // block
                          {1, 1, 1, 1, 2, 2, 2, 2},  // scenario uid
                          {10.0, 11.0, 20.0, 21.0, 110.0, 111.0, 120.0, 121.0});

  const ApertureDataCache cache(tmp.path);
  CHECK_FALSE(cache.empty());

  CHECK(cache
            .lookup("Flow",
                    "RIVER_L",
                    make_uid<Scenario>(1),
                    make_uid<Stage>(0),
                    make_uid<Block>(0))
            .value_or(-1.0)
        == doctest::Approx(10.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER_L",
                    make_uid<Scenario>(1),
                    make_uid<Stage>(1),
                    make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(21.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER_L",
                    make_uid<Scenario>(2),
                    make_uid<Stage>(0),
                    make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(111.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER_L",
                    make_uid<Scenario>(2),
                    make_uid<Stage>(1),
                    make_uid<Block>(0))
            .value_or(-1.0)
        == doctest::Approx(120.0));

  // A (scenario, stage, block) with no long row: absent, not zero.
  CHECK_FALSE(cache
                  .lookup("Flow",
                          "RIVER_L",
                          make_uid<Scenario>(3),
                          make_uid<Stage>(0),
                          make_uid<Block>(0))
                  .has_value());
}

// ---------------------------------------------------------------------------
// A SPARSE long aperture file (rows dropped for some cells) must expose
// exactly the present rows — the long-direct map is row-for-row.
// ---------------------------------------------------------------------------
TEST_CASE("ApertureDataCache long-layout sparse rows")  // NOLINT
{
  using namespace gtopt;
  using aperture_test_helpers::write_test_parquet_long;

  const TmpDir tmp("test_aperture_cache_long_sparse");

  // Scenario 7 only has stage 1 rows; scenario 8 only block 0 rows.
  write_test_parquet_long(tmp.path / "Flow" / "RIVER_S.parquet",
                          {1, 1, 0, 1},  // stage
                          {0, 1, 0, 0},  // block
                          {7, 7, 8, 8},  // scenario uid
                          {70.0, 71.0, 80.0, 81.0});

  const ApertureDataCache cache(tmp.path);
  CHECK_FALSE(cache.empty());

  CHECK(cache
            .lookup("Flow",
                    "RIVER_S",
                    make_uid<Scenario>(7),
                    make_uid<Stage>(1),
                    make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(71.0));
  CHECK(cache
            .lookup("Flow",
                    "RIVER_S",
                    make_uid<Scenario>(8),
                    make_uid<Stage>(0),
                    make_uid<Block>(0))
            .value_or(-1.0)
        == doctest::Approx(80.0));
  // Dropped cell: absent.
  CHECK_FALSE(cache
                  .lookup("Flow",
                          "RIVER_S",
                          make_uid<Scenario>(7),
                          make_uid<Stage>(0),
                          make_uid<Block>(0))
                  .has_value());
}

TEST_CASE(  // NOLINT
    "ApertureDataCache unreadable aperture_directory falls back, never throws")
{
  // Options fuzz (after 1.4.0): sddp_options.aperture_directory = 4096 x 'x'
  // threw std::filesystem_error (File name too long) inside the noexcept
  // SDDPMethod constructor -> std::terminate (SIGABRT).
  const TmpDir tmp("test_aperture_cache_unreadable");

  SUBCASE("path longer than PATH_MAX")
  {
    const auto too_long = tmp.path / std::string(5000, 'x');
    std::optional<ApertureDataCache> cache;
    CHECK_NOTHROW(cache.emplace(too_long));
    CHECK((cache && cache->empty()));
  }

  SUBCASE("component longer than NAME_MAX")
  {
    const auto long_name = tmp.path / std::string(300, 'y') / "z";
    std::optional<ApertureDataCache> cache;
    CHECK_NOTHROW(cache.emplace(long_name));
    CHECK((cache && cache->empty()));
  }

  SUBCASE("a regular file instead of a directory")
  {
    const auto file = tmp.path / "not_a_dir";
    std::ofstream(file) << "x";
    std::optional<ApertureDataCache> cache;
    CHECK_NOTHROW(cache.emplace(file));
    CHECK((cache && cache->empty()));
  }

  SUBCASE("missing directory")
  {
    std::optional<ApertureDataCache> cache;
    CHECK_NOTHROW(cache.emplace(tmp.path / "missing"));
    CHECK((cache && cache->empty()));
  }
}

TEST_CASE("ApertureDataCache compact ElementData")  // NOLINT
{
  using Cache = ApertureDataCache;
  const auto key = [](int sc, int st, int bl)
  {
    return Cache::InnerKey {
        .scenario_uid = make_uid<Scenario>(sc),
        .stage_uid = make_uid<Stage>(st),
        .block_uid = make_uid<Block>(bl),
    };
  };

  SUBCASE("from_map sorts and keeps every entry")
  {
    Cache::LoadMap map;
    for (int sc = 3; sc >= 1; --sc) {
      for (int st = 1; st <= 4; ++st) {
        for (int bl = 5; bl >= 1; --bl) {
          map.try_emplace(key(sc, st, bl), (sc * 100.0) + (st * 10.0) + bl);
        }
      }
    }
    const auto ref = map;
    const auto data = Cache::ElementData::from_map(map);
    CHECK(data.size() == ref.size());
    // A full 3 x (4 x 5) cross product: the grid form, no presence bits.
    CHECK(data.is_grid());
    CHECK(data.present.empty());
    CHECK(data.keys.empty());
    std::vector<Cache::InnerKey> seen;
    data.for_each([&seen](const Cache::InnerKey& k, double /*v*/)
                  { seen.push_back(k); });
    CHECK(seen.size() == ref.size());
    CHECK(std::ranges::is_sorted(seen));
    CHECK(std::ranges::adjacent_find(seen) == seen.end());
    for (const auto& [k, v] : ref) {
      CHECK(data.find(k).value_or(-1.0) == doctest::Approx(v));
    }
    CHECK_FALSE(data.find(key(4, 1, 1)).has_value());
    CHECK_FALSE(data.find(key(0, 1, 1)).has_value());
    CHECK_FALSE(data.find(key(2, 9, 1)).has_value());
  }

  SUBCASE("empty")
  {
    const auto data = Cache::ElementData::from_map({});
    CHECK(data.size() == 0);
    CHECK_FALSE(data.find(key(1, 1, 1)).has_value());
  }

  SUBCASE("merge: union, the existing value wins")
  {
    Cache::LoadMap a;
    a.try_emplace(key(1, 1, 1), 1.0);
    a.try_emplace(key(1, 1, 3), 3.0);
    Cache::LoadMap b;
    b.try_emplace(key(1, 1, 2), 20.0);
    b.try_emplace(key(1, 1, 3), 30.0);  // duplicate: keeps 3.0
    b.try_emplace(key(2, 1, 1), 40.0);
    auto data = Cache::ElementData::from_map(a);
    data.merge(Cache::ElementData::from_map(b));
    CHECK(data.size() == 4);
    std::vector<Cache::InnerKey> seen;
    data.for_each([&seen](const Cache::InnerKey& k, double /*v*/)
                  { seen.push_back(k); });
    CHECK(std::ranges::is_sorted(seen));
    CHECK(data.find(key(1, 1, 1)).value_or(-1.0) == doctest::Approx(1.0));
    CHECK(data.find(key(1, 1, 2)).value_or(-1.0) == doctest::Approx(20.0));
    CHECK(data.find(key(1, 1, 3)).value_or(-1.0) == doctest::Approx(3.0));
    CHECK(data.find(key(2, 1, 1)).value_or(-1.0) == doctest::Approx(40.0));
    // Merging nothing changes nothing.
    data.merge({});
    CHECK(data.size() == 4);
  }
}

TEST_CASE(  // NOLINT
    "ApertureDataCache compact layout matches the loaded files")
{
  const TmpDir tmp("test_aperture_cache_compact");
  write_test_parquet(tmp.path / "Flow" / "A.parquet",
                     {1, 1, 2, 2},
                     {1, 2, 1, 2},
                     {{1, {1.0, 2.0, 3.0, 4.0}}, {7, {5.0, 6.0, 7.0, 8.0}}});
  const ApertureDataCache cache(tmp.path);
  CHECK(cache.num_entries() == 8);
  // A full 2 x 4 grid of float-exact values: 4 bytes per entry plus the
  // grid, names and buckets -- below the former 20 B per entry.
  CHECK(cache.resident_bytes() >= 8 * sizeof(float));
  const auto layout = cache.layout_stats();
  CHECK(layout.grid_elements == 1);
  CHECK(layout.sparse_elements == 0);
  CHECK(layout.float_elements == 1);
  CHECK(layout.distinct_grids == 1);
  CHECK(cache
            .lookup("Flow",
                    "A",
                    make_uid<Scenario>(7),
                    make_uid<Stage>(2),
                    make_uid<Block>(1))
            .value_or(-1.0)
        == doctest::Approx(7.0));
  CHECK(cache.scenario_uids().size() == 2);
}

// ── Compact grid layout invariants (2026-12-22) ────────────────────────────

namespace
{

using AdcCache = ApertureDataCache;

[[nodiscard]] auto adc_key(int sc, int st, int bl) -> AdcCache::InnerKey
{
  return AdcCache::InnerKey {
      .scenario_uid = make_uid<Scenario>(sc),
      .stage_uid = make_uid<Stage>(st),
      .block_uid = make_uid<Block>(bl),
  };
}

/// Every (key, value) of @p data, ascending.
[[nodiscard]] auto adc_entries(const AdcCache::ElementData& data)
    -> std::vector<std::pair<AdcCache::InnerKey, double>>
{
  std::vector<std::pair<AdcCache::InnerKey, double>> out;
  data.for_each([&out](const AdcCache::InnerKey& k, double v)
                { out.emplace_back(k, v); });
  return out;
}

/// The lookups of @p data reproduce @p ref bit for bit, and miss
/// everything else on the probe grid.
void adc_check_exact(const AdcCache::ElementData& data,
                     const AdcCache::LoadMap& ref)
{
  CHECK(data.size() == ref.size());
  for (const auto& [k, v] : ref) {
    const auto got = data.find(k);
    REQUIRE(got.has_value());
    CHECK(std::bit_cast<std::uint64_t>(got.value_or(0.0))
          == std::bit_cast<std::uint64_t>(v));
  }
  for (int sc = 0; sc <= 6; ++sc) {
    for (int st = 0; st <= 6; ++st) {
      for (int bl = 0; bl <= 6; ++bl) {
        const auto k = adc_key(sc, st, bl);
        CHECK(data.find(k).has_value() == ref.contains(k));
      }
    }
  }
  const auto entries = adc_entries(data);
  CHECK(entries.size() == ref.size());
  CHECK(std::ranges::is_sorted(
      entries, {}, [](const auto& e) { return e.first; }));
}

}  // namespace

TEST_CASE("ApertureDataCache grid layout - exact values")  // NOLINT
{
  SUBCASE("non-float values stay double, bit for bit")
  {
    AdcCache::LoadMap map;
    for (int sc = 1; sc <= 3; ++sc) {
      for (int st = 1; st <= 4; ++st) {
        for (int bl = 1; bl <= 2; ++bl) {
          // 0.1 multiples are not exact floats.
          map.try_emplace(
              adc_key(sc, st, bl),
              0.1 * static_cast<double>((sc * 100) + (st * 10) + bl));
        }
      }
    }
    const auto data = AdcCache::ElementData::from_map(map);
    CHECK(data.is_grid());
    CHECK_FALSE(data.is_float());
    CHECK(data.dvalues.size() == 3 * 4 * 2);
    adc_check_exact(data, map);
  }

  SUBCASE("float-exact values are held as float, read back exactly")
  {
    AdcCache::LoadMap map;
    for (int sc = 1; sc <= 3; ++sc) {
      for (int st = 1; st <= 4; ++st) {
        for (int bl = 1; bl <= 2; ++bl) {
          map.try_emplace(adc_key(sc, st, bl),
                          0.25 * static_cast<double>(sc + st + bl));
        }
      }
    }
    const auto data = AdcCache::ElementData::from_map(map);
    CHECK(data.is_float());
    CHECK(data.dvalues.empty());
    CHECK(data.own_bytes() == data.fvalues.capacity() * sizeof(float));
    adc_check_exact(data, map);
  }

  SUBCASE("one non-float value keeps the whole element double")
  {
    AdcCache::LoadMap map;
    map.try_emplace(adc_key(1, 1, 1), 1.0);
    map.try_emplace(adc_key(1, 1, 2), 2.0);
    map.try_emplace(adc_key(2, 1, 1), 3.0);
    map.try_emplace(adc_key(2, 1, 2), 1.0 / 3.0);
    const auto data = AdcCache::ElementData::from_map(map);
    CHECK_FALSE(data.is_float());
    adc_check_exact(data, map);
  }

  SUBCASE("special values: -0.0, huge, denormal, infinity")
  {
    AdcCache::LoadMap map;
    map.try_emplace(adc_key(1, 1, 1), -0.0);
    map.try_emplace(adc_key(1, 1, 2), 1e300);  // overflows a float
    map.try_emplace(adc_key(1, 2, 1), 4.9e-324);  // double denormal
    map.try_emplace(adc_key(1, 2, 2), std::numeric_limits<double>::infinity());
    const auto data = AdcCache::ElementData::from_map(map);
    CHECK_FALSE(data.is_float());
    adc_check_exact(data, map);
    // -0.0 keeps its sign bit.
    CHECK(std::signbit(data.find(adc_key(1, 1, 1)).value_or(1.0)));
  }

  SUBCASE("-0.0 and infinity alone are float-exact")
  {
    AdcCache::LoadMap map;
    map.try_emplace(adc_key(1, 1, 1), -0.0);
    map.try_emplace(adc_key(1, 1, 2), std::numeric_limits<double>::infinity());
    const auto data = AdcCache::ElementData::from_map(map);
    CHECK(data.is_float());
    adc_check_exact(data, map);
    CHECK(std::signbit(data.find(adc_key(1, 1, 1)).value_or(1.0)));
  }
}

TEST_CASE(
    "ApertureDataCache grid layout - holes and sparse fallback")  // NOLINT
{
  SUBCASE("a few holes: grid with presence bits")
  {
    AdcCache::LoadMap map;
    for (int sc = 1; sc <= 4; ++sc) {
      for (int st = 1; st <= 5; ++st) {
        for (int bl = 1; bl <= 3; ++bl) {
          if ((sc + st + bl) % 7 == 0) {
            continue;  // missing cell
          }
          map.try_emplace(adc_key(sc, st, bl), 0.1 * (sc + st + bl));
        }
      }
    }
    REQUIRE(map.size() < 4 * 5 * 3);
    const auto data = AdcCache::ElementData::from_map(map);
    CHECK(data.is_grid());
    CHECK_FALSE(data.present.empty());
    adc_check_exact(data, map);
  }

  SUBCASE("a diagonal: sparse keys (a grid would be larger)")
  {
    AdcCache::LoadMap map;
    for (int i = 1; i <= 6; ++i) {
      map.try_emplace(adc_key(i, i, i), 0.1 * i);
    }
    const auto data = AdcCache::ElementData::from_map(map);
    CHECK_FALSE(data.is_grid());
    CHECK(data.keys.size() == 6);
    adc_check_exact(data, map);
  }

  SUBCASE("a single entry")
  {
    AdcCache::LoadMap map;
    map.try_emplace(adc_key(3, 2, 1), 42.5);
    const auto data = AdcCache::ElementData::from_map(map);
    adc_check_exact(data, map);
  }

  SUBCASE("merge across layouts keeps the existing value")
  {
    AdcCache::LoadMap a;
    for (int st = 1; st <= 3; ++st) {
      a.try_emplace(adc_key(1, st, 1), 0.1 * st);
    }
    AdcCache::LoadMap b;
    b.try_emplace(adc_key(1, 2, 1), 99.0);  // duplicate: a wins
    b.try_emplace(adc_key(5, 6, 6), 7.0);
    auto data = AdcCache::ElementData::from_map(a);
    data.merge(AdcCache::ElementData::from_map(b));
    AdcCache::LoadMap want = a;
    want.try_emplace(adc_key(5, 6, 6), 7.0);
    adc_check_exact(data, want);
    CHECK(data.find(adc_key(1, 2, 1)).value_or(-1.0) == doctest::Approx(0.2));
  }
}

TEST_CASE(  // NOLINT
    "ApertureDataCache grid layout - shared grid, same values as the files")
{
  const TmpDir tmp("test_aperture_cache_grid_shared");
  // Three elements on the same 3 scenarios x 2 stages x 2 blocks keys,
  // one on other keys.
  const std::vector<int32_t> stages {1, 1, 2, 2};
  const std::vector<int32_t> blocks {1, 2, 1, 2};
  for (const std::string_view name : {"A", "B", "C"}) {
    const double base = (name.front() - 'A' + 1) * 0.1;
    write_test_parquet(tmp.path / "Flow" / (std::string {name} + ".parquet"),
                       stages,
                       blocks,
                       {{1, {base, base + 1, base + 2, base + 3}},
                        {2, {base + 4, base + 5, base + 6, base + 7}},
                        {3, {base + 8, base + 9, base + 10, base + 11}}});
  }
  write_test_parquet(tmp.path / "Flow" / "D.parquet", {5}, {9}, {{4, {0.5}}});
  const ApertureDataCache cache(tmp.path);
  CHECK(cache.num_entries() == (3 * 12) + 1);
  const auto layout = cache.layout_stats();
  CHECK(layout.grid_elements == 4);
  CHECK(layout.sparse_elements == 0);
  CHECK(layout.distinct_grids == 2);  // A/B/C share one grid
  CHECK(layout.float_elements == 1);  // only D (0.5) is float-exact
  for (const std::string_view name : {"A", "B", "C"}) {
    CAPTURE(name);
    const double base = (name.front() - 'A' + 1) * 0.1;
    for (int sc = 1; sc <= 3; ++sc) {
      for (int k = 0; k < 4; ++k) {
        const double want = base + static_cast<double>(((sc - 1) * 4) + k);
        const auto got = cache.lookup("Flow",
                                      name,
                                      make_uid<Scenario>(sc),
                                      make_uid<Stage>(stages[k]),
                                      make_uid<Block>(blocks[k]));
        REQUIRE(got.has_value());
        CHECK(std::bit_cast<std::uint64_t>(got.value_or(0.0))
              == std::bit_cast<std::uint64_t>(want));
      }
    }
    CHECK_FALSE(cache
                    .lookup("Flow",
                            name,
                            make_uid<Scenario>(4),
                            make_uid<Stage>(1),
                            make_uid<Block>(1))
                    .has_value());
  }
  CHECK(cache
            .lookup("Flow",
                    "D",
                    make_uid<Scenario>(4),
                    make_uid<Stage>(5),
                    make_uid<Block>(9))
            .value_or(-1.0)
        == doctest::Approx(0.5));
  CHECK(cache.scenario_uids().size() == 4);
  // Below the former 20 B per entry (keys + doubles) with names counted.
  CHECK(cache.resident_bytes() < (cache.num_entries() * 20) + 4096);
}
