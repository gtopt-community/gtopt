// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Validation framework core: Diagnostic / ValidationResult, the check
// registry, the deterministic parallel runner, the executor and the
// reporters.  Helpers carry a `vfw_` prefix so unity builds do not
// collide.

#include <atomic>
#include <cstddef>
#include <format>
#include <stdexcept>
#include <string>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_validation.hpp>
#include <gtopt/validation/check_registry.hpp>
#include <gtopt/validation/check_runner.hpp>
#include <gtopt/validation/diagnostic.hpp>
#include <gtopt/validation/report.hpp>

using namespace gtopt;

namespace
{

/// A toy model: a list of integers, a "scale" an exclusive pass may edit.
struct VfwModel
{
  std::vector<int> items {};
  int scale {1};
};

/// Errors for negative items, warnings for items above 100.
void vfw_check_items(ValidationResult& r,
                     const VfwModel& m,
                     std::size_t first,
                     std::size_t last)
{
  for (std::size_t i = first; i < last && i < m.items.size(); ++i) {
    const int v = m.items[i] * m.scale;
    if (v < 0) {
      r.errors.push_back(std::format("item {} is negative ({})", i, v));
    } else if (v > 100) {
      r.warnings.push_back(std::format("item {} is large ({})", i, v));
    }
  }
}

constexpr std::size_t vfw_parts = 7;

[[nodiscard]] std::pair<std::size_t, std::size_t> vfw_range(const VfwModel& m,
                                                            std::size_t part)
{
  const auto n = m.items.size();
  const auto chunk = (n + vfw_parts - 1) / vfw_parts;
  return {part * chunk, std::min(n, (part + 1) * chunk)};
}

[[nodiscard]] CheckRegistry<VfwModel> vfw_registry()
{
  CheckRegistry<VfwModel> reg;
  reg.add("count",
          [](ValidationResult& r, const VfwModel& m)
          {
            if (m.items.empty()) {
              r.errors.emplace_back("no items");
            }
          });
  reg.add(CheckFamily<VfwModel> {
      .name = "items",
      .num_parts = [](const VfwModel&) { return vfw_parts; },
      .run_part =
          [](ValidationResult& r, const VfwModel& m, std::size_t p)
      {
        const auto [a, b] = vfw_range(m, p);
        vfw_check_items(r, m, a, b);
      },
  });
  reg.add(CheckFamily<VfwModel> {
      .name = "rescale",
      .run_exclusive =
          [](ValidationResult& r, VfwModel& m)
      {
        m.scale = 2;
        r.warnings.emplace_back("scale doubled");
      },
  });
  reg.add(CheckFamily<VfwModel> {
      .name = "items_after",
      .num_parts = [](const VfwModel&) { return vfw_parts; },
      .run_part =
          [](ValidationResult& r, const VfwModel& m, std::size_t p)
      {
        const auto [a, b] = vfw_range(m, p);
        vfw_check_items(r, m, a, b);
      },
  });
  reg.add(
      "expensive",
      [](ValidationResult& r, const VfwModel&)
      { r.warnings.emplace_back("costly check ran"); },
      CheckCost::costly);
  return reg;
}

[[nodiscard]] VfwModel vfw_model(std::size_t n)
{
  VfwModel m;
  for (std::size_t i = 0; i < n; ++i) {
    m.items.push_back(static_cast<int>((i * 37) % 251) - 20);
  }
  return m;
}

/// Reference: the families by hand, in order, on one thread.
[[nodiscard]] ValidationResult vfw_reference(VfwModel m, bool costly)
{
  ValidationResult r;
  if (m.items.empty()) {
    r.errors.emplace_back("no items");
  }
  vfw_check_items(r, m, 0, m.items.size());
  m.scale = 2;
  r.warnings.emplace_back("scale doubled");
  vfw_check_items(r, m, 0, m.items.size());
  if (costly) {
    r.warnings.emplace_back("costly check ran");
  }
  return r;
}

}  // namespace

TEST_CASE("ValidationResult - add, meta and diagnostics")  // NOLINT
{
  ValidationResult r;
  CHECK(r.ok());
  r.warnings.emplace_back("plain warning");
  r.add_error("bad pmax",
              DiagnosticMeta {
                  .family = "ranges",
                  .element_class = "Generator",
                  .uid = "3",
                  .name = "g3",
                  .field = "pmax",
                  .value = "-1",
              });
  r.add(Diagnostic {
      .severity = Severity::warning,
      .meta = {.family = "sanity", .rule = "xr"},
      .message = "high X/R",
  });
  CHECK_FALSE(r.ok());
  CHECK(r.size() == 3);
  REQUIRE(r.errors.size() == 1);
  REQUIRE(r.warnings.size() == 2);
  CHECK(r.errors[0] == "bad pmax");
  CHECK(r.meta_of(Severity::error, 0).field == "pmax");
  CHECK(r.meta_of(Severity::warning, 0) == DiagnosticMeta {});
  CHECK(r.meta_of(Severity::warning, 1).rule == "xr");
  CHECK(r.meta_of(Severity::warning, 7) == DiagnosticMeta {});

  const auto diags = r.diagnostics();
  REQUIRE(diags.size() == 3);
  CHECK(diags[0].severity == Severity::warning);
  CHECK(diags[0].message == "plain warning");
  CHECK(diags[1].message == "high X/R");
  CHECK(diags[2].severity == Severity::error);
  CHECK(diags[2].meta.uid == "3");
  CHECK(severity_name(Severity::error) == "error");
  CHECK(severity_name(Severity::warning) == "warning");
}

TEST_CASE("ValidationResult - append stamps the family")  // NOLINT
{
  ValidationResult a;
  a.errors.emplace_back("e0");
  ValidationResult b;
  b.errors.emplace_back("e1");
  b.add_error("e2", {.family = "own"});
  b.warnings.emplace_back("w0");
  a.append(std::move(b), "fam");
  REQUIRE(a.errors.size() == 3);
  CHECK(a.errors[2] == "e2");
  CHECK(a.meta_of(Severity::error, 0).family.empty());
  CHECK(a.meta_of(Severity::error, 1).family == "fam");
  CHECK(a.meta_of(Severity::error, 2).family == "own");
  CHECK(a.meta_of(Severity::warning, 0).family == "fam");

  // no family, no metadata: the meta vectors stay empty
  ValidationResult c;
  ValidationResult d;
  d.errors.emplace_back("x");
  c.append(std::move(d));
  CHECK(c.errors.size() == 1);
  CHECK(c.error_meta.empty());
}

TEST_CASE("CheckRegistry - registration rules")  // NOLINT
{
  CheckRegistry<VfwModel> reg;
  reg.add("a", [](ValidationResult&, const VfwModel&) {});
  CHECK(reg.size() == 1);
  CHECK(reg.find("a") != nullptr);
  CHECK(reg.find("b") == nullptr);
  CHECK_THROWS_AS(reg.add("a", [](ValidationResult&, const VfwModel&) {}),
                  std::invalid_argument);
  CHECK_THROWS_AS(reg.add("", [](ValidationResult&, const VfwModel&) {}),
                  std::invalid_argument);
  CHECK_THROWS_AS(reg.add(CheckFamily<VfwModel> {.name = "none"}),
                  std::invalid_argument);
  CHECK_THROWS_AS(reg.add(CheckFamily<VfwModel> {
                      .name = "two",
                      .run = [](ValidationResult&, const VfwModel&) {},
                      .run_exclusive = [](ValidationResult&, VfwModel&) {},
                  }),
                  std::invalid_argument);
  // half a partitioned form is no form
  CHECK_THROWS_AS(reg.add(CheckFamily<VfwModel> {
                      .name = "half",
                      .num_parts = [](const VfwModel&) { return 2UZ; },
                  }),
                  std::invalid_argument);
  const auto reg2 = vfw_registry();
  REQUIRE(reg2.size() == 5);
  CHECK(reg2.families()[1].partitioned());
  CHECK(reg2.families()[2].exclusive());
  CHECK(reg2.families()[4].cost == CheckCost::costly);
}

TEST_CASE("run_checks - identical result for every thread count")  // NOLINT
{
  const auto reg = vfw_registry();
  for (const std::size_t n : {0UZ, 1UZ, 5UZ, 300UZ, 5000UZ}) {
    CAPTURE(n);
    const auto ref = vfw_reference(vfw_model(n), /*costly=*/false);
    for (const int threads : {1, 2, 3, 8, 0}) {
      CAPTURE(threads);
      for (int rep = 0; rep < 3; ++rep) {
        auto m = vfw_model(n);
        CheckRunReport report;
        const auto r = run_checks(reg,
                                  m,
                                  CheckRunOptions {
                                      .threads = threads,
                                      .work_size = 1,
                                      .min_parallel_size = 0,
                                  },
                                  &report);
        CHECK(r.errors == ref.errors);
        CHECK(r.warnings == ref.warnings);
        CHECK(m.scale == 2);  // the exclusive pass ran on the model
        CHECK(report.timings.size() == reg.size());
        CHECK(report.timings[4].skipped);
        CHECK(report.timings[1].parts == vfw_parts);
        if (threads == 1) {
          CHECK(report.threads == 1);
        } else {
          CHECK(report.threads >= 2);
        }
      }
    }
  }
}

TEST_CASE("run_checks - family stamp and costly opt-in")  // NOLINT
{
  const auto reg = vfw_registry();
  auto m = vfw_model(50);
  const auto r = run_checks(reg,
                            m,
                            CheckRunOptions {
                                .threads = 4,
                                .min_parallel_size = 0,
                                .run_costly = true,
                            });
  const auto ref = vfw_reference(vfw_model(50), /*costly=*/true);
  CHECK(r.errors == ref.errors);
  CHECK(r.warnings == ref.warnings);
  REQUIRE_FALSE(r.warnings.empty());
  CHECK(r.warnings.back() == "costly check ran");
  CHECK(r.meta_of(Severity::warning, r.warnings.size() - 1).family
        == "expensive");
  for (std::size_t i = 0; i < r.errors.size(); ++i) {
    const auto fam = r.meta_of(Severity::error, i).family;
    CHECK((fam == "items" || fam == "items_after"));
  }
  // parallel and serial give the same metadata too
  auto m1 = vfw_model(50);
  const auto r1 = run_checks(reg,
                             m1,
                             CheckRunOptions {
                                 .threads = 1,
                                 .run_costly = true,
                             });
  CHECK(r1 == r);
}

TEST_CASE("run_checks - size threshold keeps small models serial")  // NOLINT
{
  const auto reg = vfw_registry();
  auto m = vfw_model(10);
  CheckRunReport report;
  (void)run_checks(reg,
                   m,
                   CheckRunOptions {
                       .threads = 8,
                       .work_size = 10,
                       .min_parallel_size = 1000,
                   },
                   &report);
  CHECK(report.threads == 1);
  CHECK(report.wall_ms >= 0.0);
  CHECK_FALSE(report.slowest(3).empty());
}

TEST_CASE("run_checks - exceptions propagate after all tasks")  // NOLINT
{
  CheckRegistry<VfwModel> reg;
  std::atomic<int> ran {0};
  reg.add("ok1", [&](ValidationResult&, const VfwModel&) { ++ran; });
  reg.add("boom",
          [](ValidationResult&, const VfwModel&)
          { throw std::runtime_error("boom"); });
  reg.add("ok2", [&](ValidationResult&, const VfwModel&) { ++ran; });
  for (const int threads : {1, 4}) {
    ran = 0;
    VfwModel m;
    CHECK_THROWS_WITH_AS((void)run_checks(reg,
                                          m,
                                          CheckRunOptions {
                                              .threads = threads,
                                              .min_parallel_size = 0,
                                          }),
                         "boom",
                         std::runtime_error);
    if (threads > 1) {
      CHECK(ran.load() == 2);  // every sibling joined before the throw
    }
  }
}

TEST_CASE("ValidationExecutor - for_each_index")  // NOLINT
{
  SUBCASE("serial keeps index order")
  {
    ValidationExecutor exec(1);
    CHECK_FALSE(exec.parallel());
    std::vector<std::size_t> seen;
    exec.for_each_index(5, [&](std::size_t i) { seen.push_back(i); });
    CHECK(seen == std::vector<std::size_t> {0, 1, 2, 3, 4});
  }
  SUBCASE("parallel fills every slot once")
  {
    ValidationExecutor exec(4);
    CHECK(exec.parallel());
    CHECK(exec.threads() == 4);
    std::vector<int> slot(1000, 0);
    exec.for_each_index(slot.size(), [&](std::size_t i) { slot[i] += 1; });
    CHECK(std::ranges::all_of(slot, [](int v) { return v == 1; }));
    // a custom submission order still covers every index
    std::vector<std::size_t> order(slot.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
      order[i] = order.size() - 1 - i;
    }
    exec.for_each_index(
        slot.size(), [&](std::size_t i) { slot[i] += 1; }, order);
    CHECK(std::ranges::all_of(slot, [](int v) { return v == 2; }));
  }
  SUBCASE("size gate forces serial")
  {
    ValidationExecutor exec(8, /*parallel_allowed=*/false);
    CHECK(exec.threads() == 1);
  }
  SUBCASE("thread resolution")
  {
    CHECK(resolve_validation_threads(1) == 1);
    CHECK(resolve_validation_threads(6) == 6);
    CHECK(resolve_validation_threads(0) >= 1);
    CHECK(resolve_validation_threads(-3) >= 1);
  }
  SUBCASE("exception after join")
  {
    ValidationExecutor exec(4);
    std::atomic<int> done {0};
    CHECK_THROWS_AS(exec.for_each_index(64,
                                        [&](std::size_t i)
                                        {
                                          if (i == 3) {
                                            throw std::logic_error("x");
                                          }
                                          ++done;
                                        }),
                    std::logic_error);
    CHECK(done.load() == 63);
  }
}

TEST_CASE("validation report - JSON round trip")  // NOLINT
{
  ValidationResult r;
  r.warnings.emplace_back(R"(odd "quoted" \ text)");
  r.add_error("bad", {.family = "ranges", .uid = "7", .name = "g7"});
  const auto json = validation_result_to_json(r);
  const auto rep = daw::json::from_json<ValidationReport>(json);
  CHECK_FALSE(rep.ok);
  CHECK(rep.num_errors == 1);
  CHECK(rep.num_warnings == 1);
  REQUIRE(rep.diagnostics.size() == 2);
  CHECK(rep.diagnostics[0].severity == "warning");
  CHECK(rep.diagnostics[0].message == R"(odd "quoted" \ text)");
  CHECK(rep.diagnostics[1].severity == "error");
  CHECK(rep.diagnostics[1].family == "ranges");
  CHECK(rep.diagnostics[1].uid == "7");
  CHECK(rep.diagnostics[1].name == "g7");

  const auto empty = daw::json::from_json<ValidationReport>(
      validation_result_to_json(ValidationResult {}));
  CHECK(empty.ok);
  CHECK(empty.diagnostics.empty());

  // the log reporter accepts any result (smoke)
  log_validation_result(r, "Test");
}
