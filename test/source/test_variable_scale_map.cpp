/**
 * @file      test_variable_scale_map.hpp
 * @brief     Unit tests for VariableScaleMap lookup
 * @date      2026-03-25
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <bit>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/basic_types.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/variable_scale.hpp>

using namespace gtopt;

TEST_CASE("VariableScaleMap - Empty map returns default 1.0")
{
  const VariableScaleMap map {};

  CHECK(map.empty());
  CHECK(map.lookup("Bus", "theta") == doctest::Approx(1.0));
  CHECK(map.lookup("Reservoir", "energy", 42) == doctest::Approx(1.0));
}

TEST_CASE("VariableScaleMap - Per-class lookup")
{
  const std::vector<VariableScale> scales {
      {
          .class_name = "Bus",
          .variable = "theta",
          .uid = unknown_uid,
          .scale = 1000.0,
      },
      {
          .class_name = "Reservoir",
          .variable = "energy",
          .uid = unknown_uid,
          .scale = 0.001,
      },
  };

  const VariableScaleMap map {scales};

  CHECK_FALSE(map.empty());
  CHECK(map.lookup("Bus", "theta") == doctest::Approx(1000.0));
  CHECK(map.lookup("Reservoir", "energy") == doctest::Approx(0.001));
  // Any UID should match the per-class entry
  CHECK(map.lookup("Bus", "theta", 5) == doctest::Approx(1000.0));
  CHECK(map.lookup("Reservoir", "energy", 99) == doctest::Approx(0.001));
}

TEST_CASE("VariableScaleMap - Per-element lookup takes priority")
{
  const std::vector<VariableScale> scales {
      {
          .class_name = "Battery",
          .variable = "energy",
          .uid = unknown_uid,
          .scale = 100.0,
      },
      {
          .class_name = "Battery",
          .variable = "energy",
          .uid = 42,
          .scale = 999.0,
      },
  };

  const VariableScaleMap map {scales};

  // UID 42 gets the per-element override
  CHECK(map.lookup("Battery", "energy", 42) == doctest::Approx(999.0));
  // Other UIDs fall back to per-class
  CHECK(map.lookup("Battery", "energy", 1) == doctest::Approx(100.0));
  CHECK(map.lookup("Battery", "energy", 99) == doctest::Approx(100.0));
  // No UID falls back to per-class
  CHECK(map.lookup("Battery", "energy") == doctest::Approx(100.0));
}

TEST_CASE("VariableScaleMap - Unknown class/variable returns 1.0")
{
  const std::vector<VariableScale> scales {
      {
          .class_name = "Bus",
          .variable = "theta",
          .uid = unknown_uid,
          .scale = 1000.0,
      },
  };

  const VariableScaleMap map {scales};

  CHECK(map.lookup("Bus", "flow") == doctest::Approx(1.0));
  CHECK(map.lookup("Line", "theta") == doctest::Approx(1.0));
  CHECK(map.lookup("Generator", "power") == doctest::Approx(1.0));
}

TEST_CASE("VariableScaleMap - Multiple per-element entries")
{
  const std::vector<VariableScale> scales {
      {
          .class_name = "Reservoir",
          .variable = "volume",
          .uid = 1,
          .scale = 10.0,
      },
      {
          .class_name = "Reservoir",
          .variable = "volume",
          .uid = 2,
          .scale = 20.0,
      },
      {
          .class_name = "Reservoir",
          .variable = "volume",
          .uid = 3,
          .scale = 30.0,
      },
  };

  const VariableScaleMap map {scales};

  CHECK(map.lookup("Reservoir", "volume", 1) == doctest::Approx(10.0));
  CHECK(map.lookup("Reservoir", "volume", 2) == doctest::Approx(20.0));
  CHECK(map.lookup("Reservoir", "volume", 3) == doctest::Approx(30.0));
  // No per-class entry, so fallback to 1.0
  CHECK(map.lookup("Reservoir", "volume", 99) == doctest::Approx(1.0));
  CHECK(map.lookup("Reservoir", "volume") == doctest::Approx(1.0));
}

namespace
{

[[nodiscard]] bool same_bits(double a, double b) noexcept
{
  return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}

/// Per-class + per-element entries over a few (class, variable) pairs,
/// including a pair with ONLY per-element entries and one with none.
[[nodiscard]] std::vector<VariableScale> mixed_scales()
{
  return {
      {.class_name = "Bus", .variable = "theta", .scale = 1e-4},
      {.class_name = "Line", .variable = "seg_p", .scale = 2.5},
      {.class_name = "Line", .variable = "seg_p", .uid = 7, .scale = 3.5},
      {.class_name = "Line", .variable = "seg_p", .uid = 9, .scale = 0.25},
      {.class_name = "Battery", .variable = "energy", .uid = 4, .scale = 10.0},
      {.class_name = "Reservoir", .variable = "energy", .scale = 1000.0},
  };
}

}  // namespace

TEST_CASE("VariableScaleMap - resolve_class splits the uid-free part")
{
  const auto scales = mixed_scales();
  const VariableScaleMap map {scales};

  const auto bus = map.resolve_class("Bus", "theta");
  CHECK(bus.class_scale == doctest::Approx(1e-4));
  CHECK_FALSE(bus.has_element_entries);

  const auto seg = map.resolve_class("Line", "seg_p");
  CHECK(seg.class_scale == doctest::Approx(2.5));
  CHECK(seg.has_element_entries);

  // Only per-element entries: class part is the 1.0 default.
  const auto bat = map.resolve_class("Battery", "energy");
  CHECK(bat.class_scale == doctest::Approx(1.0));
  CHECK(bat.has_element_entries);

  const auto none = map.resolve_class("Line", "seg_n");
  CHECK(none.class_scale == doctest::Approx(1.0));
  CHECK_FALSE(none.has_element_entries);

  CHECK_FALSE(
      VariableScaleMap {}.resolve_class("Bus", "theta").has_element_entries);
}

TEST_CASE("VariableScaleCache - equals VariableScaleMap::lookup bitwise")
{
  const auto scales = mixed_scales();
  const VariableScaleMap map {scales};
  VariableScaleCache cache;

  // Many (class, variable) pairs (more than the slot count) so slots
  // collide and get evicted; uids hit and miss the per-element entries.
  const std::vector<std::string> classes {
      "Bus",
      "Line",
      "Battery",
      "Reservoir",
      "Generator",
      "Demand",
  };
  const std::vector<std::string> vars {
      "theta",
      "seg_p",
      "seg_n",
      "energy",
      "flow_p",
      "loss_p",
      "x",
  };
  std::mt19937 rng {12345};  // NOLINT(bugprone-random-generator-seed)
  std::uniform_int_distribution<std::size_t> pc(0, classes.size() - 1);
  std::uniform_int_distribution<std::size_t> pv(0, vars.size() - 1);
  std::uniform_int_distribution<int> pu(-1, 12);
  int mismatches = 0;
  for (int i = 0; i < 20000; ++i) {
    const std::string_view cls = classes[pc(rng)];
    const std::string_view var = vars[pv(rng)];
    const Uid uid = pu(rng);
    if (!same_bits(cache.lookup(map, cls, var, uid), map.lookup(cls, var, uid)))
    {
      ++mismatches;
    }
  }
  CHECK(mismatches == 0);

  CHECK(cache.lookup(map, "Line", "seg_p", 7) == doctest::Approx(3.5));
  CHECK(cache.lookup(map, "Line", "seg_p", 9) == doctest::Approx(0.25));
  CHECK(cache.lookup(map, "Line", "seg_p", 8) == doctest::Approx(2.5));
  CHECK(cache.lookup(map, "Line", "seg_p", unknown_uid)
        == doctest::Approx(2.5));
  CHECK(cache.lookup(map, "Battery", "energy", 4) == doctest::Approx(10.0));
  CHECK(cache.lookup(map, "Battery", "energy", 5) == doctest::Approx(1.0));
}

TEST_CASE("VariableScaleCache - keyed on view identity, equal text agrees")
{
  const auto scales = mixed_scales();
  const VariableScaleMap map {scales};
  VariableScaleCache cache;

  // Different addresses, equal text: same answer from either view.
  const std::string cls2 = "Reservoir";
  const std::string var2 = "energy";
  const std::string cls3 = "Reservoir";  // own buffer, same text
  const std::string var3 = "energy";
  REQUIRE(cls2.data() != cls3.data());
  CHECK(cache.lookup(map, cls2, var2, 3) == doctest::Approx(1000.0));
  CHECK(cache.lookup(map, cls3, var3, 3) == doctest::Approx(1000.0));
  CHECK(cache.lookup(map, cls2, var2, 3) == doctest::Approx(1000.0));

  // Same class pointer, different variable view (a prefix of the same
  // text has a different size): resolved separately.
  const std::string_view seg_p = "seg_p";
  CHECK(cache.lookup(map, "Line", seg_p, 1) == doctest::Approx(2.5));
  CHECK(cache.lookup(map, "Line", seg_p.substr(0, 3), 1)
        == doctest::Approx(1.0));

  // clear() drops everything; a new map after clear() is honoured.
  const std::vector<VariableScale> other {
      {.class_name = "Bus", .variable = "theta", .scale = 0.5},
  };
  const VariableScaleMap map2 {other};
  CHECK(cache.lookup(map, "Bus", "theta", 1) == doctest::Approx(1e-4));
  cache.clear();
  CHECK(cache.lookup(map2, "Bus", "theta", 1) == doctest::Approx(0.5));
}

TEST_CASE("LinearProblem add_col scale equals the map lookup")  // NOLINT
{
  const auto scales = mixed_scales();
  LinearProblem lp;
  lp.set_variable_scale_map(VariableScaleMap {scales});
  const VariableScaleMap ref {scales};

  struct Q
  {
    std::string_view cls;
    std::string_view var;
    Uid uid;
  };
  const std::vector<Q> qs {
      {.cls = "Line", .var = "seg_p", .uid = 7},
      {.cls = "Line", .var = "seg_p", .uid = 8},
      {.cls = "Bus", .var = "theta", .uid = 1},
      {.cls = "Battery", .var = "energy", .uid = 4},
      {.cls = "Battery", .var = "energy", .uid = 5},
      {.cls = "Line", .var = "seg_n", .uid = 7},
      {.cls = "Line", .var = "seg_p", .uid = 9},
  };
  int ctx = 0;
  for (int rep = 0; rep < 3; ++rep) {
    for (const auto& q : qs) {
      const auto c = lp.add_col({
          .scale = 4.0,  // pre-set; kept when the map resolves to 1.0
          .class_name = q.cls,
          .variable_name = q.var,
          .variable_uid = q.uid,
          .context =
              make_stage_context(make_uid<Scenario>(1), make_uid<Stage>(++ctx)),
      });
      const double expect = ref.lookup(q.cls, q.var, q.uid);
      CHECK(same_bits(lp.get_col_scale(c), expect != 1.0 ? expect : 4.0));
    }
  }

  // Replacing the map invalidates the memo.
  const std::vector<VariableScale> other {
      {.class_name = "Bus", .variable = "theta", .scale = 0.5},
  };
  lp.set_variable_scale_map(VariableScaleMap {other});
  const auto c = lp.add_col({
      .class_name = "Bus",
      .variable_name = "theta",
      .variable_uid = 1,
      .context =
          make_stage_context(make_uid<Scenario>(1), make_uid<Stage>(999)),
  });
  CHECK(lp.get_col_scale(c) == doctest::Approx(0.5));
}
