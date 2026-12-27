// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_non_finite_solution.cpp
 * @brief     A solver's "optimal" with unusable values is refused
 *
 * A scripted backend answers each solve with a given status, objective,
 * primal, reduced costs and row duals, so every value of a solution can be
 * NaN, infinite or a solver's infinity (1e30).  Checked: the algorithm
 * fallback runs, nothing of the refused solution is published (status,
 * incumbent, bound, duals), under every low-memory mode, for an LP, a
 * MIP, the incumbent of a stopped MIP and the fixed-integer pass.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solution_check.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

constexpr double nfs_nan = std::numeric_limits<double>::quiet_NaN();
constexpr double nfs_inf = std::numeric_limits<double>::infinity();

enum class NfsStatus : std::uint8_t
{
  optimal,
  stopped_with_incumbent,
  infeasible,
};

/// What the scripted backend reports after one solve (2 columns, 1 row).
struct NfsAnswer
{
  NfsStatus status {NfsStatus::optimal};
  double obj {7.0};
  std::vector<double> x {3.0, 4.0};
  std::vector<double> rc {0.5, 0.25};
  std::vector<double> y {1.5};
};

struct NfsScript
{
  std::vector<NfsAnswer> answers;  ///< the last one repeats
  std::size_t solves {0};
  std::size_t dual_reads {0};
};

class NfsBackend final : public SolverBackend
{
public:
  explicit NfsBackend(std::shared_ptr<NfsScript> script)
      : m_script_(std::move(script))
  {
  }

  [[nodiscard]] std::string_view solver_name() const noexcept override
  {
    return "scripted";
  }
  [[nodiscard]] std::string solver_version() const override { return "1"; }
  [[nodiscard]] double infinity() const noexcept override { return 1e30; }
  [[nodiscard]] bool supports_mip() const noexcept override { return true; }
  void set_prob_name(const std::string& name) override { m_name_ = name; }
  [[nodiscard]] std::string get_prob_name() const override { return m_name_; }

  void load_problem(int ncols,
                    int nrows,
                    const int* /*matbeg*/,
                    const int* /*matind*/,
                    const double* /*matval*/,
                    const double* collb,
                    const double* colub,
                    const double* obj,
                    const double* rowlb,
                    const double* rowub) override
  {
    m_collb_.assign(collb, collb + ncols);
    m_colub_.assign(colub, colub + ncols);
    m_obj_.assign(obj, obj + ncols);
    m_rowlb_.assign(rowlb, rowlb + nrows);
    m_rowub_.assign(rowub, rowub + nrows);
    m_integer_.assign(static_cast<std::size_t>(ncols), 0);
  }
  [[nodiscard]] int get_num_cols() const override
  {
    return static_cast<int>(m_collb_.size());
  }
  [[nodiscard]] int get_num_rows() const override
  {
    return static_cast<int>(m_rowlb_.size());
  }

  void add_col(double lb, double ub, double obj) override
  {
    m_collb_.push_back(lb);
    m_colub_.push_back(ub);
    m_obj_.push_back(obj);
    m_integer_.push_back(0);
  }
  void add_cols(int num_cols,
                const int* /*colbeg*/,
                const int* /*colind*/,
                const double* /*colval*/,
                const double* collb,
                const double* colub,
                const double* colobj) override
  {
    for (int i = 0; i < num_cols; ++i) {
      add_col(collb[i], colub[i], colobj[i]);
    }
  }
  void set_col_lower(int index, double value) override
  {
    m_collb_[static_cast<std::size_t>(index)] = value;
  }
  void set_col_upper(int index, double value) override
  {
    m_colub_[static_cast<std::size_t>(index)] = value;
  }
  void set_obj_coeff(int index, double value) override
  {
    m_obj_[static_cast<std::size_t>(index)] = value;
  }

  void add_row(int /*num_elements*/,
               const int* /*columns*/,
               const double* /*elements*/,
               double rowlb,
               double rowub) override
  {
    m_rowlb_.push_back(rowlb);
    m_rowub_.push_back(rowub);
  }
  void add_rows(int num_rows,
                const int* /*rowbeg*/,
                const int* /*rowind*/,
                const double* /*rowval*/,
                const double* rowlb,
                const double* rowub) override
  {
    for (int i = 0; i < num_rows; ++i) {
      add_row(0, nullptr, nullptr, rowlb[i], rowub[i]);
    }
  }
  void set_row_lower(int index, double value) override
  {
    m_rowlb_[static_cast<std::size_t>(index)] = value;
  }
  void set_row_upper(int index, double value) override
  {
    m_rowub_[static_cast<std::size_t>(index)] = value;
  }
  void set_row_bounds(int index, double lb, double ub) override
  {
    set_row_lower(index, lb);
    set_row_upper(index, ub);
  }
  void delete_rows(int /*num*/, const int* /*indices*/) override {}

  [[nodiscard]] double get_coeff(int /*row*/, int /*col*/) const override
  {
    return 0.0;
  }
  void set_coeff(int /*row*/, int /*col*/, double /*value*/) override {}
  [[nodiscard]] bool supports_set_coeff() const noexcept override
  {
    return false;
  }

  void set_continuous(int index) override
  {
    m_integer_[static_cast<std::size_t>(index)] = 0;
  }
  void set_integer(int index) override
  {
    m_integer_[static_cast<std::size_t>(index)] = 1;
  }
  [[nodiscard]] bool is_continuous(int index) const override
  {
    return !is_integer(index);
  }
  [[nodiscard]] bool is_integer(int index) const override
  {
    return m_integer_[static_cast<std::size_t>(index)] != 0;
  }

  [[nodiscard]] const double* col_lower() const override
  {
    return m_collb_.data();
  }
  [[nodiscard]] const double* col_upper() const override
  {
    return m_colub_.data();
  }
  [[nodiscard]] const double* obj_coefficients() const override
  {
    return m_obj_.data();
  }
  [[nodiscard]] const double* row_lower() const override
  {
    return m_rowlb_.data();
  }
  [[nodiscard]] const double* row_upper() const override
  {
    return m_rowub_.data();
  }
  [[nodiscard]] const double* col_solution() const override
  {
    return m_now_.x.data();
  }
  [[nodiscard]] const double* reduced_cost() const override
  {
    ++m_script_->dual_reads;
    return m_now_.rc.data();
  }
  [[nodiscard]] const double* row_price() const override
  {
    ++m_script_->dual_reads;
    return m_now_.y.data();
  }
  [[nodiscard]] double obj_value() const override { return m_now_.obj; }
  /// A warm start only: the solution stays the last solve's.
  void set_col_solution(const double* /*sol*/) override {}
  void set_row_price(const double* /*price*/) override {}

  void initial_solve() override { next_answer(); }
  void resolve() override { next_answer(); }
  void engage_robust_solve() override {}
  void disengage_robust_solve() noexcept override {}

  [[nodiscard]] bool is_proven_optimal() const override
  {
    return m_solved_ && m_now_.status == NfsStatus::optimal;
  }
  [[nodiscard]] bool is_abandoned() const override { return false; }
  [[nodiscard]] bool is_proven_primal_infeasible() const override
  {
    return m_solved_ && m_now_.status == NfsStatus::infeasible;
  }
  [[nodiscard]] bool is_proven_dual_infeasible() const override
  {
    return false;
  }
  [[nodiscard]] std::pair<int, std::string> raw_status() const override
  {
    return {42, "scripted status"};
  }
  [[nodiscard]] bool has_mip_incumbent() const override
  {
    return m_solved_ && m_now_.status != NfsStatus::infeasible
        && std::ranges::contains(m_integer_, 1);
  }
  [[nodiscard]] std::optional<SolverBound> best_bound() const override
  {
    return SolverBound {.value = 6.0, .from_mip = true};
  }

  void apply_options(const SolverOptions& opts) override
  {
    m_algorithm_ = opts.algorithm;
  }
  [[nodiscard]] SolverOptions optimal_options() const override { return {}; }
  [[nodiscard]] LPAlgo get_algorithm() const override { return m_algorithm_; }
  [[nodiscard]] int get_threads() const override { return 1; }
  [[nodiscard]] bool get_presolve() const override { return false; }
  [[nodiscard]] int get_log_level() const override { return 0; }
  [[nodiscard]] std::optional<double> get_kappa() const override
  {
    return std::nullopt;
  }
  void open_log(FILE* /*file*/, int /*level*/) override {}
  void close_log() override {}
  void push_names(const std::vector<std::string>& /*col_names*/,
                  const std::vector<std::string>& /*row_names*/) override
  {
  }
  [[nodiscard]] bool write_lp(const char* /*filename*/,
                              LpFileFormat /*format*/) override
  {
    return false;
  }

  [[nodiscard]] std::unique_ptr<SolverBackend> clone() const override
  {
    auto copy = std::make_unique<NfsBackend>(m_script_);
    copy->m_name_ = m_name_;
    copy->m_collb_ = m_collb_;
    copy->m_colub_ = m_colub_;
    copy->m_obj_ = m_obj_;
    copy->m_rowlb_ = m_rowlb_;
    copy->m_rowub_ = m_rowub_;
    copy->m_integer_ = m_integer_;
    copy->m_now_ = m_now_;
    copy->m_solved_ = m_solved_;
    return copy;
  }

private:
  void next_answer()
  {
    const auto& all = m_script_->answers;
    m_now_ = all[std::min(m_script_->solves, all.size() - 1)];
    ++m_script_->solves;
    m_solved_ = true;
  }

  std::shared_ptr<NfsScript> m_script_;
  std::string m_name_ {"scripted"};
  std::vector<double> m_collb_;
  std::vector<double> m_colub_;
  std::vector<double> m_obj_;
  std::vector<double> m_rowlb_;
  std::vector<double> m_rowub_;
  std::vector<int> m_integer_;
  NfsAnswer m_now_;
  bool m_solved_ {false};
  LPAlgo m_algorithm_ {LPAlgo::default_algo};
};

struct NfsCase
{
  std::shared_ptr<NfsScript> script;
  LinearInterface li;
};

[[nodiscard]] NfsCase nfs_case(std::vector<NfsAnswer> answers,
                               LowMemoryMode mode,
                               bool integer = false)
{
  LinearProblem lp("nfs");
  const auto a = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 1.0,
      .is_integer = integer,
  });
  const auto b = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 1.0,
  });
  SparseRow row;
  row[a] = 1.0;
  row[b] = 1.0;
  row.lowb = 7.0;
  row.uppb = LinearProblem::DblMax;
  std::ignore = lp.add_row(std::move(row));
  const auto flat = lp.flatten({});

  auto script = std::make_shared<NfsScript>();
  script->answers = std::move(answers);
  LinearInterface li {std::make_unique<NfsBackend>(script)};
  li.load_flat(flat);
  li.set_low_memory(mode);
  return {.script = std::move(script), .li = std::move(li)};
}

[[nodiscard]] SolverOptions nfs_options(int max_fallbacks)
{
  SolverOptions opts;
  opts.max_fallbacks = max_fallbacks;
  opts.log_level = 0;
  return opts;
}

/// Nothing of a refused solution is visible.
void nfs_check_nothing_published(LinearInterface& li)
{
  CHECK_FALSE(li.is_optimal());
  CHECK(li.get_status() == 1);
  CHECK_FALSE(li.has_mip_incumbent());
  CHECK_FALSE(li.has_usable_solution());
  CHECK_FALSE(li.best_bound().has_value());
  const auto published = li.solution_bound();
  CHECK_FALSE(published.objective.has_value());
  CHECK_FALSE(published.best_bound.has_value());
  CHECK(li.get_col_cost_raw().empty());
  CHECK(li.get_col_cost().empty());
  CHECK(li.get_row_dual_raw().empty());
  CHECK(li.get_row_dual().empty());
}

void nfs_check_good(LinearInterface& li)
{
  CHECK(li.is_optimal());
  CHECK(li.get_status() == 0);
  CHECK(li.get_obj_value() == doctest::Approx(7.0));
  const auto x = li.get_col_sol_raw();
  REQUIRE(x.size() == 2);
  CHECK(x[0] == doctest::Approx(3.0));
  const auto rc = li.get_col_cost_raw();
  REQUIRE(rc.size() == 2);
  CHECK(rc[0] == doctest::Approx(0.5));
  const auto y = li.get_row_dual_raw();
  REQUIRE(y.size() == 1);
  CHECK(y[0] == doctest::Approx(1.5));
  REQUIRE(li.best_bound().has_value());
  CHECK(li.best_bound().value_or(SolverBound {}).value == doctest::Approx(6.0));
}

[[nodiscard]] NfsAnswer nfs_bad(SolutionPart part, double value)
{
  NfsAnswer a;
  switch (part) {
    case SolutionPart::objective:
      a.obj = value;
      break;
    case SolutionPart::primal:
      a.x[1] = value;
      break;
    case SolutionPart::reduced_cost:
      a.rc[1] = value;
      break;
    case SolutionPart::row_dual:
      a.y[0] = value;
      break;
  }
  return a;
}

constexpr auto nfs_bad_values = {nfs_nan, nfs_inf, -nfs_inf, 1e30, -1e30, 1e20};
constexpr auto nfs_modes = {LowMemoryMode::off, LowMemoryMode::compress};

}  // namespace

TEST_CASE("solution check - limit and first bad value")  // NOLINT
{
  CHECK(solution_value_limit(1e30) == doctest::Approx(1e20));
  CHECK(solution_value_limit(nfs_inf) == doctest::Approx(1e20));
  CHECK(solution_value_limit(1e15) == doctest::Approx(1e15));

  CHECK(solution_value_ok(0.0, 1e20));
  CHECK(solution_value_ok(-9.9e19, 1e20));
  for (const double v : nfs_bad_values) {
    CAPTURE(v);
    CHECK_FALSE(solution_value_ok(v, 1e20));
    const std::vector<double> values {
        1.0,
        v,
        v,
    };
    CHECK(first_bad_solution_value(values, 1e20).value_or(99) == 1);
  }
  const std::vector<double> good {
      1.0,
      -1e19,
      0.0,
  };
  CHECK_FALSE(first_bad_solution_value(good, 1e20).has_value());
  CHECK_FALSE(first_bad_solution_value({}, 1e20).has_value());
}

TEST_CASE("Unusable solution - a bad objective or primal is refused")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    for (const auto part : {SolutionPart::objective, SolutionPart::primal}) {
      for (const double v : nfs_bad_values) {
        for (const bool integer : {false, true}) {
          CAPTURE(solution_part_name(part));
          CAPTURE(v);
          CAPTURE(integer);
          CAPTURE(static_cast<int>(mode));
          auto c = nfs_case({nfs_bad(part, v)}, mode, integer);
          const auto r = c.li.resolve(nfs_options(2));
          CHECK_FALSE(r.has_value());
          CHECK(c.script->solves == 3);  // the fallback cycle ran
          nfs_check_nothing_published(c.li);

          // The same through initial_solve.
          CHECK_FALSE(c.li.initial_solve(nfs_options(0)).has_value());
          nfs_check_nothing_published(c.li);
        }
      }
    }
  }
}

TEST_CASE("Unusable solution - the fallback solve is taken")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    CAPTURE(static_cast<int>(mode));
    auto c =
        nfs_case({nfs_bad(SolutionPart::primal, nfs_inf), NfsAnswer {}}, mode);
    REQUIRE(c.li.resolve(nfs_options(2)).has_value());
    CHECK(c.script->solves == 2);
    nfs_check_good(c.li);
  }
}

TEST_CASE("Unusable solution - a good one passes in one solve")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    CAPTURE(static_cast<int>(mode));
    auto c = nfs_case({NfsAnswer {}}, mode);
    REQUIRE(c.li.initial_solve(nfs_options(2)).has_value());
    CHECK(c.script->solves == 1);
    CHECK(c.li.has_finite_duals());
    nfs_check_good(c.li);
  }
}

TEST_CASE("Unusable solution - LP duals, extracted with the solve")  // NOLINT
{
  for (const auto part : {SolutionPart::reduced_cost, SolutionPart::row_dual}) {
    for (const double v : nfs_bad_values) {
      CAPTURE(solution_part_name(part));
      CAPTURE(v);
      auto c = nfs_case({nfs_bad(part, v)}, LowMemoryMode::compress);
      CHECK_FALSE(c.li.resolve(nfs_options(2)).has_value());
      CHECK(c.script->solves == 3);
      nfs_check_nothing_published(c.li);
    }
  }
}

TEST_CASE("Unusable solution - LP duals, checked when first read")  // NOLINT
{
  for (const auto part : {SolutionPart::reduced_cost, SolutionPart::row_dual}) {
    for (const double v : nfs_bad_values) {
      CAPTURE(solution_part_name(part));
      CAPTURE(v);
      auto c = nfs_case({nfs_bad(part, v), NfsAnswer {}}, LowMemoryMode::off);
      REQUIRE(c.li.resolve(nfs_options(2)).has_value());
      CHECK(c.script->solves == 1);
      // Nobody asked for duals: the solve did not read them.
      CHECK(c.script->dual_reads == 0);

      CHECK_FALSE(c.li.has_finite_duals());
      nfs_check_nothing_published(c.li);
      CHECK(c.li.refused_solution_error().status == 1);

      // The next solve starts clean.
      REQUIRE(c.li.resolve(nfs_options(2)).has_value());
      nfs_check_good(c.li);
    }
  }

  SUBCASE("a plain getter checks too")
  {
    auto c = nfs_case({nfs_bad(SolutionPart::reduced_cost, nfs_nan)},
                      LowMemoryMode::off);
    REQUIRE(c.li.resolve(nfs_options(0)).has_value());
    CHECK(c.li.is_optimal());
    CHECK(c.li.get_col_cost().empty());
    nfs_check_nothing_published(c.li);
  }
}

TEST_CASE("Unusable solution - the duals of a MIP are not checked")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    CAPTURE(static_cast<int>(mode));
    auto answer = nfs_bad(SolutionPart::reduced_cost, nfs_nan);
    answer.y[0] = nfs_nan;
    auto c = nfs_case({answer}, mode, /*integer=*/true);
    REQUIRE(c.li.resolve(nfs_options(2)).has_value());
    CHECK(c.li.has_finite_duals());
    CHECK(c.li.is_optimal());
  }
}

TEST_CASE("Unusable solution - incumbent of a stopped MIP")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    CAPTURE(static_cast<int>(mode));
    auto good = NfsAnswer {.status = NfsStatus::stopped_with_incumbent};
    auto ok = nfs_case({good}, mode, /*integer=*/true);
    CHECK_FALSE(ok.li.resolve(nfs_options(0)).has_value());
    CHECK(ok.li.has_mip_incumbent());
    CHECK(ok.li.has_usable_solution());

    for (const auto part : {SolutionPart::objective, SolutionPart::primal}) {
      for (const double v : nfs_bad_values) {
        CAPTURE(solution_part_name(part));
        CAPTURE(v);
        auto bad = nfs_bad(part, v);
        bad.status = NfsStatus::stopped_with_incumbent;
        auto c = nfs_case({bad}, mode, /*integer=*/true);
        CHECK_FALSE(c.li.resolve(nfs_options(0)).has_value());
        nfs_check_nothing_published(c.li);
      }
    }
  }
}

TEST_CASE("Unusable solution - fixed-integer LP")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    for (const auto part : {SolutionPart::objective,
                            SolutionPart::primal,
                            SolutionPart::reduced_cost,
                            SolutionPart::row_dual})
    {
      CAPTURE(static_cast<int>(mode));
      CAPTURE(solution_part_name(part));
      auto c = nfs_case({NfsAnswer {}, nfs_bad(part, nfs_nan)},
                        mode,
                        /*integer=*/true);
      REQUIRE(c.li.resolve(nfs_options(0)).has_value());
      const auto polish = c.li.polish_mip(nfs_options(0));
      REQUIRE(polish.has_value());
      CHECK(polish.value_or(LinearInterface::MipPolishOutcome {}).bailed);

      // The MIP incumbent stands, without duals and with its own bound.
      CHECK(c.li.has_usable_solution());
      CHECK(c.li.duals_unavailable());
      CHECK(c.li.has_finite_duals());
      CHECK(c.li.is_integer(ColIndex {0}));
      const auto x = c.li.get_col_sol_raw();
      REQUIRE(x.size() == 2);
      CHECK(x[0] == doctest::Approx(3.0));
      CHECK(x[1] == doctest::Approx(4.0));
      CHECK(c.li.get_obj_value() == doctest::Approx(7.0));
      CHECK(c.li.get_row_dual_raw().empty());
      const auto published = c.li.solution_bound();
      CHECK(published.objective.value_or(-1.0) == doctest::Approx(7.0));
      CHECK(published.best_bound.value_or(SolverBound {}).value
            == doctest::Approx(6.0));
    }
  }
}

TEST_CASE("Unusable solution - a crossover retry of the fixed LP")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    CAPTURE(static_cast<int>(mode));
    // The refused fixed LP has a NaN on the integer column itself: the
    // retry must fix the column at the incumbent, not at that value.
    auto bad = NfsAnswer {};
    bad.x[0] = nfs_nan;
    auto c =
        nfs_case({NfsAnswer {}, bad, NfsAnswer {}}, mode, /*integer=*/true);
    auto opts = nfs_options(0);
    opts.mip_polish_crossover = CrossoverMode::none;
    REQUIRE(c.li.resolve(opts).has_value());
    const auto polish = c.li.polish_mip(opts);
    REQUIRE(polish.has_value());
    CHECK(polish.value_or(LinearInterface::MipPolishOutcome {}).polished);
    CHECK(c.script->solves == 3);
    CHECK(c.li.get_col_low_raw()[0] == doctest::Approx(3.0));
    CHECK(c.li.get_col_upp_raw()[0] == doctest::Approx(3.0));
    nfs_check_good(c.li);
  }
}

TEST_CASE("Unusable solution - one error line per refusal")  // NOLINT
{
  const test::LogCapture logs;
  auto c =
      nfs_case({nfs_bad(SolutionPart::primal, nfs_inf)}, LowMemoryMode::off);
  CHECK_FALSE(c.li.resolve(nfs_options(0)).has_value());
  const auto messages = logs.messages();
  CHECK(std::ranges::count_if(messages,
                              [](const std::string& m)
                              { return m.contains("unusable solution"); })
        == 1);
  CHECK(logs.contains("scripted returned an unusable solution (status 42"));
  CHECK(logs.contains("primal value 1"));
}

TEST_CASE("Unusable solution - release and clone keep the refusal")  // NOLINT
{
  SUBCASE("release_backend")
  {
    auto c = nfs_case({nfs_bad(SolutionPart::primal, nfs_nan)},
                      LowMemoryMode::compress);
    CHECK_FALSE(c.li.resolve(nfs_options(0)).has_value());
    c.li.release_backend();
    CHECK_FALSE(c.li.is_optimal());
    CHECK(c.li.get_status() != 0);
    CHECK(c.li.get_row_dual_raw().empty());
  }
  SUBCASE("native clone")
  {
    auto c = nfs_case({nfs_bad(SolutionPart::primal, nfs_nan), NfsAnswer {}},
                      LowMemoryMode::off);
    CHECK_FALSE(c.li.resolve(nfs_options(0)).has_value());
    auto copy = c.li.clone();
    CHECK_FALSE(copy.is_optimal());
    REQUIRE(copy.resolve(nfs_options(0)).has_value());
    nfs_check_good(copy);
  }
}

TEST_CASE("Unusable solution - an installed solution replaces it")  // NOLINT
{
  for (const auto mode : nfs_modes) {
    CAPTURE(static_cast<int>(mode));
    auto c = nfs_case({nfs_bad(SolutionPart::objective, nfs_nan)}, mode);
    CHECK_FALSE(c.li.resolve(nfs_options(0)).has_value());
    const NfsAnswer good;
    REQUIRE(c.li.install_solution(good.x, good.rc, good.y, good.obj));
    CHECK(c.li.is_optimal());
    CHECK(c.li.get_status() == 0);
    CHECK(c.li.get_obj_value() == doctest::Approx(7.0));
    CHECK(c.li.get_row_dual_raw().size() == 1);
  }
}
