// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cstddef>
#include <expected>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/operation_table.hpp>

using namespace gtopt;

namespace
{

/// Value of an expression with a = 1, b = 2, t.x = 0; NaN-free: an error is
/// returned as text.
std::expected<double, std::string> op_value(std::string_view text)
{
  const auto expr = OperationExpr::parse(text);
  if (!expr) {
    return std::unexpected {expr.error()};
  }
  return expr->evaluate(
      [](std::string_view name) -> std::optional<double>
      {
        static const OperationValues names {
            {"a", 1.0},
            {"b", 2.0},
            {"t.x", 0.0},
        };
        const auto it = names.find(name);
        return it == names.end() ? std::nullopt : std::optional {it->second};
      });
}

std::string op_error(std::string_view text)
{
  const auto value = op_value(text);
  return value ? std::string {"no error"} : value.error();
}

/// PLP's ordinary-reserve regime of the Laguna del Maule
/// (genpdmaule.f:757-811, 977-987).
OperationTable regimen_table()
{
  return {
      .name = "regimen",
      .params = {{"v_extraord", 129.0}, {"v_ordinaria", 452.0}},
      .per_stage = {{"p_riego", {0.8, 0.8, 0.8}}},
      .inputs =
          {
              {.name = "v", .volume = "LMAULE"},
              {.name = "normal_prev", .prev = "normal", .initial = 1.0},
          },
      .outputs =
          {
              {.name = "normal", .expr = "v >= v_ordinaria + v_extraord"},
              {.name = "entering", .expr = "not normal and normal_prev"},
              {.name = "january", .expr = "month == 1 and month_start"},
              {.name = "set", .expr = "normal or entering or january"},
              {.name = "riego",
               .expr = "if(normal, 0, p_riego * (v - v_extraord))"},
          },
  };
}

}  // namespace

TEST_CASE("OperationExpr values")  // NOLINT
{
  const std::vector<std::pair<std::string_view, double>> cases {
      {"1 + 2 * 3 - 4 / 2", 5.0},
      {"8 / 2 / 2 - 1 - 1", 0.0},
      {"-a + b", 1.0},
      {"-(a + b) * -b", 6.0},
      {"2 * -b", -4.0},
      {"1.5e1 + .5", 15.5},
      {"if(a < b, 10, 20)", 10.0},
      {"if (a == b or not a != 1, 1, 2)", 1.0},
      {"clamp(5, 0, b) + min(a, b) + max(a, b) + abs(-3)", 8.0},
      {"t.x and a", 0.0},
      {"a and b", 1.0},
      {"0 or b", 1.0},
      {"1 or 0 and 0", 1.0},
      {"not 0 and 0", 0.0},
      {"not not b", 1.0},
      {"a <= 1", 1.0},
      {"a + 1 >= b * 2", 0.0},
  };
  for (const auto& [text, expected] : cases) {
    CAPTURE(text);
    CHECK(op_value(text).value_or(-999.0) == doctest::Approx(expected));
  }
}

TEST_CASE("OperationExpr evaluates only the branch it needs")  // NOLINT
{
  CHECK(op_value("if(t.x > 0, 1 / t.x, 7)").value_or(-1.0)
        == doctest::Approx(7.0));
  CHECK(op_value("t.x > 0 and 1 / t.x > 1").value_or(-1.0)
        == doctest::Approx(0.0));
  CHECK(op_value("a > 0 or 1 / t.x > 1").value_or(-1.0)
        == doctest::Approx(1.0));
}

TEST_CASE("OperationExpr errors")  // NOLINT
{
  CHECK(op_error("missing + 1").contains("unknown name 'missing'"));
  CHECK(op_error("1 / t.x").contains("division by zero"));
  CHECK(op_error("1e308 * 1e10").contains("non-finite"));
  CHECK(op_error("1 +").contains("expected a value at position 4"));
  CHECK(op_error("").contains("expected a value"));
  CHECK(op_error("sqrt(2)").contains("unknown function"));
  CHECK(op_error("clamp(1, 2)").contains("wrong arity: clamp/2"));
  CHECK(op_error("min()").contains("wrong arity"));
  CHECK(op_error("1 < 2 < 3").contains("chained comparison"));
  CHECK(op_error("(a + b").contains("expected ')'"));
  CHECK(op_error("max(a, b").contains("expected ')'"));
  CHECK(op_error("a b").contains("unexpected text"));
  CHECK(op_error("2a").contains("bad number"));
  CHECK(op_error("+1").contains("expected a value"));
  CHECK(op_error("a and and b").contains("expected a value"));
  const std::string deep(200, '(');
  CHECK(op_error(deep + "1").contains("nested too deeply"));
}

TEST_CASE("operation_seepage uses the segment of the volume")  // NOLINT
{
  // CIPRESES, plpfilemb.dat
  const std::vector<OperationSeepageSegment> segments {
      {.volume = 0.0, .slope = 0.0, .constant = 0.0},
      {.volume = 4.716, .slope = 1.337199, .constant = -6.30623048},
      {.volume = 13.0, .slope = 0.037851, .constant = 10.58481},
      {.volume = 98.0, .slope = 0.074571, .constant = 6.98653},
  };
  CHECK(operation_seepage(segments, 0.0) == doctest::Approx(0.0));
  CHECK(operation_seepage(segments, 13.0) == doctest::Approx(11.076873));
  CHECK(operation_seepage(segments, 100.0) == doctest::Approx(14.44363));
  CHECK(operation_seepage({}, 100.0) == doctest::Approx(0.0));
}

TEST_CASE("OperationTableSet follows PLP's reserve regime")  // NOLINT
{
  const OperationTableSet set {{regimen_table()}};
  CHECK(set.has_output("regimen.riego"));
  CHECK_FALSE(set.has_output("regimen.v"));
  CHECK_FALSE(set.has_output("riego"));

  double volume = 400.0;
  const auto read = [&volume](const OperationInput& input)
  {
    CHECK(input.volume.value_or("") == "LMAULE");
    return volume;
  };

  // First stage below 581 hm3 without rights: PLP provisions (entry).
  const auto s1 = set.evaluate(
      {.index = 0, .month = 4, .first_stage = true}, read, nullptr);
  CHECK(s1.at("regimen.entering") == doctest::Approx(1.0));
  CHECK(s1.at("regimen.riego") == doctest::Approx(0.8 * 271.0));

  // Still ordinary: the balance is carried, not set again.
  const auto s2 =
      set.evaluate({.index = 1, .month = 5, .month_start = true}, read, &s1);
  CHECK(s2.at("regimen.set") == doctest::Approx(0.0));

  // January re-provisions in the ordinary regime.
  const auto january =
      set.evaluate({.index = 1, .month = 1, .month_start = true}, read, &s1);
  CHECK(january.at("regimen.entering") == doctest::Approx(0.0));
  CHECK(january.at("regimen.set") == doctest::Approx(1.0));

  // At the 581 hm3 boundary the regime is normal: set to 0.
  volume = 581.0;
  const auto s3 =
      set.evaluate({.index = 2, .month = 6, .month_start = true}, read, &s2);
  CHECK(s3.at("regimen.normal") == doctest::Approx(1.0));
  CHECK(s3.at("regimen.set") == doctest::Approx(1.0));
  CHECK(s3.at("regimen.riego") == doctest::Approx(0.0));
}

TEST_CASE("OperationTableSet reads earlier tables and seepage")  // NOLINT
{
  const OperationTable later {
      .name = "later",
      .inputs = {{
          .name = "q",
          .seepage = "LAKE",
          .segments = {{.volume = 0.0, .slope = 0.1, .constant = 1.0}},
      }},
      .outputs = {{.name = "out", .expr = "q + regimen.normal"}},
  };
  const OperationTableSet set {{regimen_table(), later}};
  const auto values = set.evaluate(
      {.index = 0, .month = 4},
      [](const OperationInput& input)
      { return input.volume.value_or("") == "LAKE" ? 20.0 : 600.0; },
      nullptr);
  CHECK(values.at("later.out") == doctest::Approx(4.0));

  // The other way round the output does not exist yet.
  CHECK_THROWS_WITH_AS(OperationTableSet({later, regimen_table()}),
                       doctest::Contains("unknown name 'regimen.normal'"),
                       std::invalid_argument);
}

TEST_CASE("OperationTableSet rejects bad tables")  // NOLINT
{
  const auto check = [](OperationTable table, const char* message)
  {
    table.name = "bad";
    CHECK_THROWS_WITH_AS(OperationTableSet({std::move(table)}),
                         doctest::Contains(message),
                         std::invalid_argument);
  };
  check({.outputs = {{.name = "x", .expr = "1 +"}}},
        "'bad': output 'x': expected a value");
  check({.params = {{"month", 1.0}}}, "name 'month' is empty, reserved");
  check({.params = {{"x", 1.0}}, .outputs = {{.name = "x", .expr = "1"}}},
        "name 'x'");
  check({.inputs = {{.name = "v"}}}, "exactly one source, has 0");
  check({.inputs = {{.name = "v", .volume = "A", .right_in = "B"}}},
        "exactly one source, has 2");
  check({.inputs = {{.name = "q", .seepage = "A"}}}, "has no segments");
  check({.inputs = {{.name = "p", .prev = "none", .initial = 0.0}}},
        "unknown output 'none'");
  check({.inputs = {{.name = "p", .prev = "x"}},
         .outputs = {{.name = "x", .expr = "1"}}},
        "needs an initial value");
  CHECK_THROWS_AS(OperationTableSet({regimen_table(), regimen_table()}),
                  std::invalid_argument);
  CHECK(OperationTableSet {}.empty());
}

TEST_CASE("OperationTableSet evaluation errors name the stage")  // NOLINT
{
  const OperationTableSet set {{regimen_table()}};
  const auto read = [](const OperationInput&) { return 400.0; };
  const OperationValues none;
  CHECK_THROWS_WITH_AS(
      std::ignore = set.evaluate({.index = 3, .month = 7}, read, &none),
      doctest::Contains("'p_riego', stage 4: only 3 stage values"),
      std::runtime_error);
  CHECK_THROWS_WITH_AS(
      std::ignore = set.evaluate({.index = 1, .month = 5}, read, &none),
      doctest::Contains("no value from the previous stage"),
      std::runtime_error);

  const OperationTableSet divide {{{
      .name = "d",
      .inputs = {{.name = "v", .volume = "A"}},
      .outputs = {{.name = "x", .expr = "1 / v"}},
  }}};
  CHECK_THROWS_WITH_AS(
      std::ignore = divide.evaluate(
          {.index = 0}, [](const OperationInput&) { return 0.0; }, nullptr),
      doctest::Contains("'d', 'x', stage 1: division by zero"),
      std::runtime_error);
}

// ── The element on its own: plain numbers, no agreement ───────────────────

TEST_CASE("OperationExpr precedence and functions")  // NOLINT
{
  const std::vector<std::pair<std::string_view, double>> cases {
      {"2 + 3 * 4 == 14 and 1", 1.0},
      {"not a > b", 1.0},  // `not` is looser than a comparison
      {"1 - 2 - 3", -4.0},
      {"--2", 2.0},
      {"---2", -2.0},
      {"-2 * -3", 6.0},
      {"not not not 0", 1.0},
      {"0 and 1 or 1", 1.0},
      {"min(4)", 4.0},
      {"min(4, 3, 2, 5)", 2.0},
      {"max(-1, -2, -3)", -1.0},
      {"abs(a - b)", 1.0},
      {"clamp(-1, 0, 3)", 0.0},
      {"clamp(9, 0, 3)", 3.0},
      {"clamp(2, 0, 3)", 2.0},
      {"if(0, 1, if(1, 2, 3))", 2.0},
      {"if(a, max(a, b), 0) * 10", 20.0},
      {"a != 1", 0.0},
      {"\t( a+b )*2 ", 6.0},
      {"1e-3 * 1000", 1.0},
  };
  for (const auto& [text, expected] : cases) {
    CAPTURE(text);
    CHECK(op_value(text).value_or(-999.0) == doctest::Approx(expected));
  }
}

TEST_CASE("OperationExpr lists its names in order")  // NOLINT
{
  const auto expr = OperationExpr::parse("if(z > 1, t.x + b, min(b, 2))");
  REQUIRE(expr.has_value());
  CHECK(expr->names() == std::vector<std::string_view> {"z", "t.x", "b", "b"});
}

TEST_CASE("OperationExpr nesting limit")  // NOLINT
{
  const auto nested = [](int depth)
  {
    const auto count = static_cast<std::size_t>(depth);
    return std::string(count, '(') + "1" + std::string(count, ')');
  };
  CHECK(op_value(nested(OperationExpr::max_depth - 1)).value_or(0.0)
        == doctest::Approx(1.0));
  CHECK(
      op_error(nested(OperationExpr::max_depth)).contains("nested too deeply"));
}

TEST_CASE("OperationTableSet stage data and stage lists")  // NOLINT
{
  const OperationTableSet set {{{
      .name = "t",
      .params = {{"k", 10.0}},
      .per_stage = {{"w", {5.0, 7.0}}},
      .outputs =
          {
              {.name = "m", .expr = "month"},
              {.name = "first", .expr = "first_stage"},
              {.name = "opens", .expr = "month_start"},
              {.name = "h", .expr = "hours + k * prev_hours"},
              {.name = "w_now", .expr = "w"},
              {.name = "twice", .expr = "2 * w_now"},  // an earlier output
          },
  }}};
  const auto read = [](const OperationInput&) { return 0.0; };
  const auto s1 =
      set.evaluate({.index = 0, .month = 3, .first_stage = true, .hours = 24.0},
                   read,
                   nullptr);
  CHECK(s1.at("t.m") == doctest::Approx(3.0));
  CHECK(s1.at("t.first") == doctest::Approx(1.0));
  CHECK(s1.at("t.opens") == doctest::Approx(0.0));
  CHECK(s1.at("t.h") == doctest::Approx(24.0));
  CHECK(s1.at("t.twice") == doctest::Approx(10.0));

  const auto s2 = set.evaluate(
      {
          .index = 1,
          .month = 4,
          .month_start = true,
          .hours = 48.0,
          .prev_hours = 24.0,
      },
      read,
      &s1);
  CHECK(s2.at("t.first") == doctest::Approx(0.0));
  CHECK(s2.at("t.opens") == doctest::Approx(1.0));
  CHECK(s2.at("t.h") == doctest::Approx(288.0));
  CHECK(s2.at("t.twice") == doctest::Approx(14.0));
}

TEST_CASE("OperationTableSet carries a value from stage to stage")  // NOLINT
{
  // A counter: it starts at 3 and adds the stage number.
  const OperationTableSet set {{{
      .name = "count",
      .inputs = {{.name = "old", .prev = "total", .initial = 3.0}},
      .outputs = {{.name = "total", .expr = "old + month"}},
  }}};
  const auto read = [](const OperationInput&) { return 0.0; };
  OperationValues last;
  double expected = 3.0;
  for (std::size_t s = 0; s < 4; ++s) {
    CAPTURE(s);
    const int month = static_cast<int>(s) + 1;
    last = set.evaluate(
        {.index = s, .month = month}, read, s == 0 ? nullptr : &last);
    expected += month;
    CHECK(last.at("count.total") == doctest::Approx(expected));
  }
}

TEST_CASE("OperationTableSet asks for each input once by source")  // NOLINT
{
  const OperationTableSet set {{{
      .name = "t",
      .inputs =
          {
              {.name = "v", .volume = "lake"},
              {.name = "q", .inflow = {"river", "creek"}},
              {.name = "r", .right_in = "ledger"},
              {.name = "g", .prev_sol = "generator('g1').generation"},
          },
      .outputs = {{.name = "sum", .expr = "v + 10 * q + 100 * r + 1000 * g"}},
  }}};
  const auto values = set.evaluate(
      {},
      [](const OperationInput& input)
      {
        if (input.volume) {
          return 1.0;
        }
        if (!input.inflow.empty()) {
          return static_cast<double>(input.inflow.size());
        }
        return input.right_in ? 3.0 : 4.0;
      },
      nullptr);
  CHECK(values.at("t.sum") == doctest::Approx(4321.0));
}

TEST_CASE("OperationTableSet name rules")  // NOLINT
{
  const auto rejects = [](OperationTable table)
  {
    CHECK_THROWS_AS(OperationTableSet({std::move(table)}),
                    std::invalid_argument);
  };
  // Every stage name is reserved, also for lists, inputs and outputs.
  for (const char* reserved :
       {"month", "first_stage", "month_start", "hours", "prev_hours"})
  {
    CAPTURE(reserved);
    rejects({.name = "t", .params = {{reserved, 1.0}}});
    rejects({.name = "t", .per_stage = {{reserved, {1.0}}}});
    rejects({.name = "t", .inputs = {{.name = reserved, .volume = "A"}}});
    rejects({.name = "t", .outputs = {{.name = reserved, .expr = "1"}}});
  }
  rejects({
      .name = "t",
      .params = {{"x", 1.0}},
      .inputs = {{.name = "x", .volume = "A"}},
  });
  rejects({
      .name = "t",
      .outputs = {{.name = "x", .expr = "1"}, {.name = "x", .expr = "2"}},
  });
  // An output may not read itself or a later one.
  rejects({.name = "t", .outputs = {{.name = "x", .expr = "x + 1"}}});
  rejects({
      .name = "t",
      .outputs = {{.name = "x", .expr = "y"}, {.name = "y", .expr = "1"}},
  });
}

TEST_CASE("OperationTableSet non-finite input")  // NOLINT
{
  const OperationTableSet set {{{
      .name = "t",
      .inputs = {{.name = "v", .volume = "A"}},
      .outputs = {{.name = "x", .expr = "v"}},
  }}};
  CHECK_THROWS_AS(std::ignore = set.evaluate(
                      {},
                      [](const OperationInput&)
                      { return std::numeric_limits<double>::quiet_NaN(); },
                      nullptr),
                  std::runtime_error);
}

TEST_CASE("OperationTable without inputs or outputs")  // NOLINT
{
  const auto read = [](const OperationInput&) { return 0.0; };
  const OperationTableSet none {{{.name = "empty"}}};
  CHECK_FALSE(none.empty());
  CHECK(none.evaluate({}, read, nullptr).empty());

  const OperationTableSet constant {
      {{.name = "c", .outputs = {{.name = "x", .expr = "2"}}}}};
  CHECK(constant.evaluate({}, read, nullptr).at("c.x") == doctest::Approx(2.0));
}

TEST_CASE("operation_seepage below the first segment")  // NOLINT
{
  const std::vector<OperationSeepageSegment> segments {
      {.volume = 10.0, .slope = 1.0, .constant = 0.0},
      {.volume = 20.0, .slope = 2.0, .constant = -20.0},
  };
  CHECK(operation_seepage(segments, 5.0) == doctest::Approx(5.0));
  // The last segment that starts at or below the volume.
  CHECK(operation_seepage(segments, 15.0) == doctest::Approx(15.0));
  CHECK(operation_seepage(segments, 20.0) == doctest::Approx(20.0));
  CHECK(operation_seepage(segments, 30.0) == doctest::Approx(40.0));
}

TEST_CASE("reads_previous_solution")  // NOLINT
{
  std::vector<OperationTable> tables {regimen_table()};
  CHECK_FALSE(reads_previous_solution(tables));
  tables.front().inputs.push_back({
      .name = "g",
      .prev_sol = "generator('g1').generation",
  });
  CHECK(reads_previous_solution(tables));
  CHECK_FALSE(reads_previous_solution({}));
}
