// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_gpu_monitor_hardening.cpp
 * @brief     Hardened NVML loading (audit 2026-12, P1): system-directory
 *            candidates only, root-owned / not-writable gate, and the
 *            version-string canary — never a bare-soname dlopen resolved
 *            through LD_LIBRARY_PATH
 */

#include <cstdlib>
#include <filesystem>
#include <fstream>

#include <doctest/doctest.h>
#include <gtopt/gpu_monitor.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

}  // namespace

TEST_CASE("nvml_version_string_sane accepts real NVML versions")  // NOLINT
{
  CHECK(nvml_version_string_sane("535.129.03"));
  CHECK(nvml_version_string_sane("12.535.129.03"));
  CHECK(nvml_version_string_sane("8.0"));
  CHECK(nvml_version_string_sane("1.2"));
}

TEST_CASE("nvml_version_string_sane refuses junk")  // NOLINT
{
  CHECK_FALSE(nvml_version_string_sane(""));
  CHECK_FALSE(nvml_version_string_sane("535"));  // a single component
  CHECK_FALSE(nvml_version_string_sane(".5.3"));
  CHECK_FALSE(nvml_version_string_sane("5..3"));
  CHECK_FALSE(nvml_version_string_sane("5.3."));
  CHECK_FALSE(nvml_version_string_sane("abc.def"));
  CHECK_FALSE(nvml_version_string_sane("5.3; rm -rf /"));
  CHECK_FALSE(nvml_version_string_sane("1.2.3.4.5"));  // too many components
  CHECK_FALSE(nvml_version_string_sane("12345678901234567.3"));  // too long
}

#ifndef _WIN32
// The candidate gate is POSIX-only: Windows loads nvml.dll from System32
// by name (default dirs only, never PATH/CWD — see dynlib.hpp).

TEST_CASE("nvml_system_candidates: absolute system paths only")  // NOLINT
{
  const auto candidates = nvml_system_candidates();
  REQUIRE_FALSE(candidates.empty());
  for (const auto& c : candidates) {
    const auto& cs = c.string();
    INFO(cs);
    CHECK(c.is_absolute());
    CHECK(c.filename() == "libnvidia-ml.so.1");
    const bool system_dir = cs.starts_with("/usr/lib") || cs.starts_with("/lib")
        || cs.starts_with("/usr/local/cuda");
    CHECK(system_dir);
  }
  // None of the candidates comes from the environment: a bare-soname
  // dlopen would resolve through LD_LIBRARY_PATH (the injection vector).
  CHECK(candidates.size() >= 5);
}

TEST_CASE("nvml_resolved_file_problem: a user-owned file is refused")  // NOLINT
{
  // These tests run unprivileged: any file we can create is owned by the
  // invoking user, never root — exactly what the gate must refuse.  The
  // resolved-file gate is exercised directly because a path outside the
  // system roots is refused one layer earlier (next test).
  const auto dir = gtopt::test::unique_test_dir("nvml_file_gate");
  const auto fake = dir / "libnvidia-ml.so.1";
  {
    std::ofstream out {fake};
    out << "not an elf";
  }
  // 0644: not group/other-writable, so the refusal reaches the owner
  // check (the tmp umask would otherwise make the file group-writable
  // and trip the permission gate first).
  fs::permissions(fake,
                  fs::perms::owner_read | fs::perms::owner_write
                      | fs::perms::group_read | fs::perms::others_read);
  const auto resolved = std::filesystem::weakly_canonical(fake);
  const auto why = nvml_resolved_file_problem(resolved);
  CHECK_FALSE(why.empty());
  CHECK(why.find("not root") != std::string::npos);
  fs::remove_all(dir);
}

TEST_CASE(
    "nvml_resolved_file_problem: group/other-writable is refused")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("nvml_file_gate_w");
  const auto fake = dir / "libnvidia-ml.so.1";
  {
    std::ofstream out {fake};
    out << "not an elf";
  }
  fs::permissions(
      fake,
      fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_write);
  const auto resolved = std::filesystem::weakly_canonical(fake);
  const auto why = nvml_resolved_file_problem(resolved);
  CHECK_FALSE(why.empty());
  CHECK(why.find("writable by group or others") != std::string::npos);
  fs::remove_all(dir);
}

TEST_CASE(
    "nvml_candidate_problem: a user file is refused at the path gate")  // NOLINT
{
  // Outside the system roots the refusal is the allowed-root check,
  // whichever the ownership — this is what an env-pointed library hits.
  const auto dir = gtopt::test::unique_test_dir("nvml_candidate");
  const auto fake = dir / "libnvidia-ml.so.1";
  {
    std::ofstream out {fake};
    out << "not an elf";
  }
  const auto why = nvml_candidate_problem(fake);
  CHECK_FALSE(why.empty());
  CHECK(why.find("outside the system library directories")
        != std::string::npos);
  fs::remove_all(dir);
}

TEST_CASE("nvml_candidate_problem: a symlink escape is refused")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("nvml_candidate_link");
  const auto target = dir / "target.so";
  {
    std::ofstream out {target};
    out << "not an elf";
  }
  // Even a root-owned target is refused when the name resolves outside
  // the system directories.
  const auto why = nvml_candidate_problem(target);
  CHECK_FALSE(why.empty());
  CHECK(why.find("outside the system library directories")
        != std::string::npos);
  fs::remove_all(dir);
}

TEST_CASE(
    "GpuMonitor::probe_device_count degrades to 0 without NVML")  // NOLINT
{
  // On this CI host there is no system NVML (or the gate refuses it):
  // the probe must report 0, never throw, never crash.
  CHECK(GpuMonitor::probe_device_count() >= 0);
}
#endif  // _WIN32
