// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_run_control.cpp
 * @brief     File-based run-control API: stop-file trust (api_stop_auth)
 *            in SDDP and the monolithic method
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <tuple>

#ifndef _WIN32
#  include <pwd.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

#include <doctest/doctest.h>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/signal_manager.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

void write_text(const fs::path& p, const std::string& text)
{
  std::ofstream out {p, std::ios::trunc};
  out << text;
}

/// A regular file with exactly @p perms (independent of the umask).
void make_file(const fs::path& p, fs::perms perms)
{
  write_text(p, "{}\n");
  fs::permissions(p, perms, fs::perm_options::replace);
}

constexpr auto k_owner_rw = fs::perms::owner_read | fs::perms::owner_write;

}  // namespace

TEST_CASE("run control: stop file absent")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rc_absent");
  for (const auto auth : {ApiStopAuth::owner, ApiStopAuth::any}) {
    const auto c = check_stop_file(dir / "sddp_stop_request.json", auth);
    CHECK_FALSE(c.present);
    CHECK_FALSE(c.honoured);
  }
  CHECK_FALSE(check_stop_file(fs::path {}, ApiStopAuth::any).present);
}

TEST_CASE("run control: own regular 0600 file stops under both policies")
// NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rc_regular");
  const auto stop = dir / "sddp_stop_request.json";
  make_file(stop, k_owner_rw);
  for (const auto auth : {ApiStopAuth::owner, ApiStopAuth::any}) {
    const auto c = check_stop_file(stop, auth);
    CHECK(c.present);
    CHECK(c.honoured);
    CHECK(c.reason.empty());
  }
  // Owner read-only (0400) is fine too: only write bits of others matter.
  fs::permissions(stop, fs::perms::owner_read, fs::perm_options::replace);
  CHECK(check_stop_file(stop, ApiStopAuth::owner).honoured);
}

#ifndef _WIN32
TEST_CASE("run control: a symlinked stop file is ignored under owner")
// NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rc_symlink");
  const auto target = dir / "target.json";
  make_file(target, k_owner_rw);
  const auto stop = dir / "sddp_stop_request.json";
  fs::create_symlink(target, stop);

  const auto owner = check_stop_file(stop, ApiStopAuth::owner);
  CHECK(owner.present);
  CHECK_FALSE(owner.honoured);
  CHECK(owner.reason.contains("symbolic link"));

  // Legacy policy: existence through the symlink.
  CHECK(check_stop_file(stop, ApiStopAuth::any).honoured);

  // A dangling symlink: present but never honoured.
  fs::remove(target);
  CHECK(check_stop_file(stop, ApiStopAuth::owner).present);
  CHECK_FALSE(check_stop_file(stop, ApiStopAuth::owner).honoured);
  CHECK_FALSE(check_stop_file(stop, ApiStopAuth::any).honoured);
}

TEST_CASE("run control: world-writable stop files are ignored")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rc_writable");
  const auto stop = dir / "sddp_stop_request.json";

  SUBCASE("world-writable 0666")
  {
    make_file(stop,
              fs::perms::owner_read | fs::perms::owner_write
                  | fs::perms::group_read | fs::perms::group_write
                  | fs::perms::others_read | fs::perms::others_write);
  }
  SUBCASE("world-writable only 0602")
  {
    make_file(stop, k_owner_rw | fs::perms::others_write);
  }
  const auto owner = check_stop_file(stop, ApiStopAuth::owner);
  CHECK(owner.present);
  CHECK_FALSE(owner.honoured);
  CHECK(owner.reason.contains("writable by others"));
  CHECK(owner.reason.contains("chmod 600"));
  CHECK(check_stop_file(stop, ApiStopAuth::any).honoured);
}

TEST_CASE("run control: owner policy decision table")  // NOLINT
{
  using run_control_detail::owner_policy_problem;
  constexpr unsigned me = 1000;
  constexpr unsigned my_group = 1000;
  constexpr unsigned shared = 100;
  constexpr unsigned reg = 0100000;  // S_IFREG

  // Trusted: 0600, 0644, 0664 / 0660 in the own primary (private) group.
  CHECK(owner_policy_problem(me, my_group, reg | 0600U, me, my_group).empty());
  CHECK(owner_policy_problem(me, shared, reg | 0644U, me, my_group).empty());
  CHECK(owner_policy_problem(me, my_group, reg | 0664U, me, my_group).empty());
  CHECK(owner_policy_problem(me, my_group, reg | 0660U, me, my_group).empty());

  // Group-writable in a foreign / shared group.
  const auto foreign =
      owner_policy_problem(me, shared, reg | 0664U, me, my_group);
  CHECK(foreign.contains("writable by group 100"));
  CHECK(foreign.contains("not the user's own group"));

  // World-writable, even in the own group.
  CHECK(owner_policy_problem(me, my_group, reg | 0666U, me, my_group)
            .contains("writable by others"));
  CHECK(owner_policy_problem(me, my_group, reg | 0602U, me, my_group)
            .contains("writable by others"));

  // Another owner, whatever the mode.
  CHECK(owner_policy_problem(1001, my_group, reg | 0600U, me, my_group)
            .contains("owned by uid 1001"));
}

TEST_CASE("run control: 0664 stop file in the own primary group")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rc_private_group");
  const auto stop = dir / "sddp_stop_request.json";
  make_file(stop,
            k_owner_rw | fs::perms::group_read | fs::perms::group_write
                | fs::perms::others_read);

  passwd pw {};
  passwd* found = nullptr;
  std::array<char, 4096> buf {};
  REQUIRE(::getpwuid_r(::geteuid(), &pw, buf.data(), buf.size(), &found) == 0);
  REQUIRE(found != nullptr);
  const ::gid_t primary = found->pw_gid;

  SUBCASE("own primary group: accepted")
  {
    REQUIRE(::chown(stop.c_str(), static_cast<::uid_t>(-1), primary) == 0);
    const auto owner = check_stop_file(stop, ApiStopAuth::owner);
    CHECK(owner.present);
    CHECK(owner.honoured);
    CHECK(owner.reason.empty());
  }
  SUBCASE("another group of the user: rejected")
  {
    // Needs a supplementary group to chown to; the decision table above
    // covers the rule when the user has none.
    std::array<::gid_t, 256> groups {};
    const int n = ::getgroups(static_cast<int>(groups.size()), groups.data());
    const auto mine =
        std::span(groups).first(static_cast<std::size_t>(std::max(n, 0)));
    const auto other = std::ranges::find_if(
        mine, [primary](::gid_t g) { return g != primary; });
    if (other == mine.end()) {
      MESSAGE("no supplementary group: real-file foreign gid case skipped");
      return;
    }
    REQUIRE(::chown(stop.c_str(), static_cast<::uid_t>(-1), *other) == 0);
    const auto owner = check_stop_file(stop, ApiStopAuth::owner);
    CHECK(owner.present);
    CHECK_FALSE(owner.honoured);
    CHECK(owner.reason.contains("not the user's own group"));
    CHECK(check_stop_file(stop, ApiStopAuth::any).honoured);
  }
}

TEST_CASE("run control: a directory is not a stop file under owner")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rc_dir");
  const auto stop = dir / "sddp_stop_request.json";
  fs::create_directory(stop);
  const auto owner = check_stop_file(stop, ApiStopAuth::owner);
  CHECK(owner.present);
  CHECK_FALSE(owner.honoured);
  CHECK(owner.reason.contains("not a regular file"));
  CHECK(check_stop_file(stop, ApiStopAuth::any).honoured);
}
#endif

TEST_CASE("run control: an ignored stop file warns once")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("rc_warn_once");
  const auto stop = dir / "sddp_stop_request.json";
  make_file(stop, k_owner_rw | fs::perms::others_write);

  const gtopt::test::LogCapture capture(64);
  std::atomic<bool> warned {false};
  for (int i = 0; i < 5; ++i) {
    CHECK_FALSE(
        stop_file_requested(stop, ApiStopAuth::owner, warned, "API stop file"));
  }
  CHECK(warned.load());
  int hits = 0;
  for (const auto& m : capture.messages()) {
    if (m.contains("API stop file") && m.contains("ignored")) {
      ++hits;
    }
  }
  CHECK(hits == 1);

  // The watch wrapper: same policy, own flag.
  const StopFileWatch watch {stop, ApiStopAuth::owner, "sentinel file"};
  CHECK_FALSE(watch.requested());
  const StopFileWatch legacy {stop, ApiStopAuth::any};
  CHECK(legacy.requested());
  const StopFileWatch none {};
  CHECK(none.empty());
  CHECK_FALSE(none.requested());
}

TEST_CASE("run control: SDDPMethod honours api_stop_auth")  // NOLINT
{
  auto planning = make_3phase_hydro_planning();
  PlanningLP plp(std::move(planning));
  const auto dir = gtopt::test::unique_test_dir("rc_sddp");
  const auto stop = dir / "sddp_stop_request.json";
  const auto sentinel = dir / "sddp_stop";

  SDDPOptions owner_opts = gtopt::test::engine_sddp_options();
  owner_opts.api_stop_request_file = stop.string();
  owner_opts.sentinel_file = sentinel.string();
  SDDPMethod owner_sddp(plp, owner_opts);
  CHECK(owner_opts.api_stop_auth == ApiStopAuth::owner);  // the default

  SDDPOptions any_opts = owner_opts;
  any_opts.api_stop_auth = ApiStopAuth::any;
  SDDPMethod any_sddp(plp, any_opts);

  CHECK_FALSE(owner_sddp.should_stop());
  CHECK_FALSE(any_sddp.should_stop());

  SUBCASE("own 0600 API stop file stops the run")
  {
    make_file(stop, k_owner_rw);
    CHECK(owner_sddp.check_api_stop_request());
    CHECK(owner_sddp.should_stop());
    CHECK(any_sddp.should_stop());
  }
  SUBCASE("own 0600 sentinel stops the run")
  {
    make_file(sentinel, k_owner_rw);
    CHECK(owner_sddp.check_sentinel_stop());
    CHECK(owner_sddp.should_stop());
  }
#ifndef _WIN32
  SUBCASE("symlinked API stop file: ignored under owner, honoured under any")
  {
    const auto target = dir / "elsewhere.json";
    make_file(target, k_owner_rw);
    fs::create_symlink(target, stop);
    CHECK_FALSE(owner_sddp.check_api_stop_request());
    CHECK_FALSE(owner_sddp.should_stop());
    CHECK(any_sddp.check_api_stop_request());
    CHECK(any_sddp.should_stop());
  }
  SUBCASE("world-writable sentinel: ignored under owner")
  {
    make_file(sentinel, k_owner_rw | fs::perms::others_write);
    CHECK_FALSE(owner_sddp.check_sentinel_stop());
    CHECK_FALSE(owner_sddp.should_stop());
    CHECK(any_sddp.check_sentinel_stop());
  }
#endif
}

TEST_CASE("run control: the monolithic method honours the API stop file")
// NOLINT
{
  auto& control = ProcessControl::instance();
  control.reset_for_testing();
  const auto dir = gtopt::test::unique_test_dir("rc_monolithic");
  const auto status = dir / "solver_status.json";
  const auto stop = dir / "sddp_stop_request.json";

  const auto run = [&](ApiStopAuth auth) -> std::string
  {
    PlanningLP plp(make_3phase_hydro_planning());
    MonolithicMethod mono;
    mono.enable_api = true;
    mono.api_status_file = status.string();
    mono.api_stop_request_file = stop.string();
    mono.api_stop_auth = auth;
    mono.api_update_interval = std::chrono::milliseconds {10};
    std::ignore = mono.solve(plp, {});
    std::ifstream in {status};
    return {std::istreambuf_iterator<char> {in},
            std::istreambuf_iterator<char> {}};
  };

  SUBCASE("no stop file: done")
  {
    CHECK(run(ApiStopAuth::owner).contains("\"done\""));
    CHECK_FALSE(control.stop_requested());
  }
  SUBCASE("own 0600 stop file: stopped")
  {
    make_file(stop, k_owner_rw);
    CHECK(run(ApiStopAuth::owner).contains("\"stopped\""));
    CHECK(control.stop_requested());
    CHECK(control.stop_source() == "stop file");
  }
#ifndef _WIN32
  SUBCASE("world-writable stop file: ignored under owner")
  {
    make_file(stop, k_owner_rw | fs::perms::others_write);
    CHECK(run(ApiStopAuth::owner).contains("\"done\""));
    CHECK_FALSE(control.stop_requested());
  }
  SUBCASE("world-writable stop file: honoured under any")
  {
    make_file(stop, k_owner_rw | fs::perms::others_write);
    CHECK(run(ApiStopAuth::any).contains("\"stopped\""));
    CHECK(control.stop_requested());
  }
#endif
  control.reset_for_testing();
}
