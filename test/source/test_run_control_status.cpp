// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_run_control_status.cpp
 * @brief     Run-control API: mode of solver_status.json (api_status_mode),
 *            symlink safety of the status writers, and the
 *            confidential-mode redaction of the status document
 */

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_status_document.hpp>

#include "tmp_dir_helpers.hpp"

#ifndef _WIN32
#  include <sys/stat.h>
#endif

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

#ifndef _WIN32
void status_write_text(const fs::path& p, const std::string& text)
{
  std::ofstream out {p, std::ios::trunc};
  out << text;
}

[[nodiscard]] unsigned status_file_mode(const fs::path& p)
{
  struct stat st {};
  REQUIRE(::lstat(p.c_str(), &st) == 0);
  return static_cast<unsigned>(st.st_mode) & 07777U;
}
#endif

/// Restores the process-wide status-file mode on scope exit.
struct StatusModeGuard
{
  ApiStatusMode saved {api_status_mode()};
  StatusModeGuard() = default;
  StatusModeGuard(const StatusModeGuard&) = delete;
  StatusModeGuard& operator=(const StatusModeGuard&) = delete;
  StatusModeGuard(StatusModeGuard&&) = delete;
  StatusModeGuard& operator=(StatusModeGuard&&) = delete;
  ~StatusModeGuard() { set_api_status_mode(saved); }
};

}  // namespace

TEST_CASE("run control: api_status_file_mode values")  // NOLINT
{
  CHECK(api_status_file_mode(ApiStatusMode::owner).value_or(0) == 0600);
  CHECK(api_status_file_mode(ApiStatusMode::group).value_or(0) == 0640);
  CHECK_FALSE(api_status_file_mode(ApiStatusMode::umask).has_value());
  const StatusModeGuard guard;
  set_api_status_mode(ApiStatusMode::group);
  CHECK(api_status_mode() == ApiStatusMode::group);
  CHECK(current_api_status_file_mode().value_or(0) == 0640);
}

#ifndef _WIN32
TEST_CASE("run control: solver_status.json mode follows api_status_mode")
// NOLINT
{
  const StatusModeGuard guard;
  const auto dir = gtopt::test::unique_test_dir("rc_status_mode");
  const auto path = dir / "solver_status.json";
  const SolverStatusDocument doc {
      .status = "running",
  };

  SUBCASE("owner (default): 0600")
  {
    set_api_status_mode(ApiStatusMode::owner);
    REQUIRE(write_solver_status_document(doc, path.string()).has_value());
    CHECK(status_file_mode(path) == 0600U);
  }
  SUBCASE("group: 0640")
  {
    set_api_status_mode(ApiStatusMode::group);
    REQUIRE(write_solver_status_document(doc, path.string()).has_value());
    CHECK(status_file_mode(path) == 0640U);
  }
  SUBCASE("umask (legacy): 0666 & ~umask")
  {
    set_api_status_mode(ApiStatusMode::umask);
    const auto mask = ::umask(0);
    ::umask(mask);
    REQUIRE(write_solver_status_document(doc, path.string()).has_value());
    CHECK(status_file_mode(path) == (0666U & ~static_cast<unsigned>(mask)));
  }
  SUBCASE("SolverMonitor::write_status applies the mode too")
  {
    set_api_status_mode(ApiStatusMode::owner);
    SolverMonitor::write_status(solver_status_to_json(doc), path.string());
    CHECK(status_file_mode(path) == 0600U);
  }
}

TEST_CASE("run control: a symlink planted at solver_status.json is replaced")
// NOLINT
{
  const StatusModeGuard guard;
  set_api_status_mode(ApiStatusMode::owner);
  const auto dir = gtopt::test::unique_test_dir("rc_status_symlink");
  const auto victim = dir / "victim.txt";
  status_write_text(victim, "precious\n");
  const auto path = dir / "solver_status.json";
  fs::create_symlink(victim, path);

  const SolverStatusDocument doc {
      .status = "done",
  };
  REQUIRE(write_solver_status_document(doc, path.string()).has_value());
  CHECK_FALSE(fs::is_symlink(fs::symlink_status(path)));
  CHECK(fs::is_regular_file(fs::symlink_status(path)));
  std::ifstream in {victim};
  std::string line;
  std::getline(in, line);
  CHECK(line == "precious");
  CHECK(status_file_mode(path) == 0600U);
}
#endif

TEST_CASE("run control: confidential redaction of the status document")
// NOLINT
{
  SolverStatusDocument doc {
      .status = "running",
      .iteration = 3,
      .lower_bound = 1.5,
      .lower_bound_raw = 1.4,
      .upper_bound = 2.5,
      .agreement_rewards = 0.1,
      .upper_bound_net = 2.4,
      .gap = 0.4,
      .max_iterations = 10,
  };
  doc.history = std::vector<StatusHistoryEntry> {
      StatusHistoryEntry {
          .iteration = 1,
          .lower_bound = 1.0,
          .upper_bound = 3.0,
          .gap = 0.6,
          .cuts_added = 7,
          .iteration_s = 0.5,
          .boundary =
              StatusBoundary {
                  .expected_opex = 9.0,
              },
          .scene_upper_bounds =
              {
                  3.0,
              },
          .scene_lower_bounds =
              {
                  1.0,
              },
      },
  };
  doc.solve_bounds = std::vector<StatusSolveBound> {
      StatusSolveBound {
          .scene = 1,
          .phase = 1,
          .objective = 10.0,
          .best_bound = 9.0,
      },
  };
  redact_confidential_status(doc);
  CHECK_FALSE(doc.solve_bounds.has_value());
  CHECK_FALSE(doc.lower_bound.has_value());
  CHECK_FALSE(doc.lower_bound_raw.has_value());
  CHECK_FALSE(doc.upper_bound.has_value());
  CHECK_FALSE(doc.agreement_rewards.has_value());
  CHECK_FALSE(doc.upper_bound_net.has_value());
  CHECK_FALSE(doc.gap.has_value());
  const auto hist = doc.history.value_or(std::vector<StatusHistoryEntry> {});
  REQUIRE(hist.size() == 1);
  const auto& h = hist.front();
  CHECK_FALSE(h.lower_bound.has_value());
  CHECK_FALSE(h.upper_bound.has_value());
  CHECK_FALSE(h.gap.has_value());
  CHECK_FALSE(h.boundary.has_value());
  CHECK(h.scene_upper_bounds.empty());
  CHECK(h.scene_lower_bounds.empty());
  // Non-value members stay.
  CHECK(doc.status == "running");
  CHECK(doc.iteration.value_or(-1) == 3);
  CHECK(doc.max_iterations.value_or(-1) == 10);
  CHECK(h.cuts_added == 7);
  CHECK(h.iteration_s == doctest::Approx(0.5));

  // Outside confidential mode the serialiser keeps the values.
  const SolverStatusDocument plain {
      .status = "running",
      .lower_bound = 1.5,
  };
  REQUIRE_FALSE(confidential_mode_active());
  CHECK(solver_status_to_json(plain).contains("\"lower_bound\""));
}
