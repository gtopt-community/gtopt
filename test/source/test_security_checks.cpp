// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_security_checks.cpp
 * @brief     security_checks = auto | full | light: parsing, install
 *            detection, precedence, and the costly plugin hash it gates
 * @date      2026-12-01
 */

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/sha256.hpp>

#include "config_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace fs = std::filesystem;
using gtopt::test::config::ScopedEnv;

/// Resets the process-wide CLI / option layers on scope exit.
struct ScopedSecurityLayers
{
  ScopedSecurityLayers() = default;
  ScopedSecurityLayers(const ScopedSecurityLayers&) = delete;
  ScopedSecurityLayers(ScopedSecurityLayers&&) = delete;
  auto operator=(const ScopedSecurityLayers&) -> ScopedSecurityLayers& = delete;
  auto operator=(ScopedSecurityLayers&&) -> ScopedSecurityLayers& = delete;
  ~ScopedSecurityLayers()
  {
    set_security_checks_cli(std::nullopt);
    set_security_checks_option(std::nullopt);
  }
};

/// `<root>/bin/` + `<root>/share/gtopt/` like `cmake --install` lays out.
struct InstallLayout
{
  fs::path root;
  fs::path bin;
  fs::path marker;
};

InstallLayout make_layout(std::string_view tag, bool with_marker)
{
  const auto root = gtopt::test::unique_test_dir(tag);
  InstallLayout l {
      .root = root,
      .bin = root / "bin",
      .marker = root / "share" / "gtopt" / "gtopt-installed",
  };
  fs::create_directories(l.bin);
  fs::create_directories(l.marker.parent_path());
  if (with_marker) {
    std::ofstream(l.marker) << "gtopt test\n";
  }
  return l;
}

constexpr std::string_view k_rel = "../share/gtopt/gtopt-installed";

}  // namespace

TEST_CASE("security_checks mode names round-trip")  // NOLINT
{
  for (const auto m : {SecurityChecksMode::automatic,
                       SecurityChecksMode::full,
                       SecurityChecksMode::light})
  {
    CHECK(parse_security_checks_mode(to_string(m)) == m);
  }
  CHECK(parse_security_checks_mode("FULL") == SecurityChecksMode::full);
  CHECK(parse_security_checks_mode("Light") == SecurityChecksMode::light);
  CHECK_FALSE(parse_security_checks_mode("").has_value());
  CHECK_FALSE(parse_security_checks_mode("strict").has_value());
  CHECK_FALSE(parse_security_checks_mode("on").has_value());
}

TEST_CASE("security_checks install detection")  // NOLINT
{
  SUBCASE("installed layout with the marker")
  {
    const auto l = make_layout("sc_installed", /*with_marker=*/true);
    const auto d = detect_install(l.bin, fs::path {k_rel});
    CHECK(d.installed);
    CHECK(d.marker == l.marker.lexically_normal());
    fs::remove_all(l.root);
  }
  SUBCASE("build tree: share/gtopt exists but no marker")
  {
    // A build tree has <build>/share/gtopt/gtopt-defaults.conf but never
    // the marker (only the install step writes it), so copying a build
    // directory cannot fake an install.
    const auto l = make_layout("sc_buildtree", /*with_marker=*/false);
    std::ofstream(l.marker.parent_path() / "gtopt-defaults.conf") << "x\n";
    const auto d = detect_install(l.bin, fs::path {k_rel});
    CHECK_FALSE(d.installed);
    CHECK(d.marker == l.marker.lexically_normal());

    // ... and a copy of that tree is not an install either.
    const auto copy = gtopt::test::unique_test_path("sc_buildtree_copy");
    fs::copy(l.root, copy, fs::copy_options::recursive);
    CHECK_FALSE(detect_install(copy / "bin", fs::path {k_rel}).installed);
    fs::remove_all(copy);
    fs::remove_all(l.root);
  }
  SUBCASE("a directory named like the marker is not a marker")
  {
    const auto l = make_layout("sc_markerdir", /*with_marker=*/false);
    fs::create_directories(l.marker);
    CHECK_FALSE(detect_install(l.bin, fs::path {k_rel}).installed);
    fs::remove_all(l.root);
  }
  SUBCASE("unknown executable directory")
  {
    CHECK_FALSE(detect_install({}, fs::path {k_rel}).installed);
    CHECK_FALSE(detect_install("/tmp", {}).installed);
  }
  SUBCASE("the test binary itself runs from a build tree")
  {
    CHECK_FALSE(running_install_detection().installed);
  }
}

TEST_CASE("security_checks resolution: auto follows the install")  // NOLINT
{
  const InstallDetection installed {.installed = true, .marker = "/p/m"};
  const InstallDetection build_tree {.installed = false, .marker = "/b/m"};

  const auto a = resolve_security_checks(
      std::nullopt, std::nullopt, std::nullopt, installed);
  CHECK(a.requested == SecurityChecksMode::automatic);
  CHECK(a.source == SecurityChecksSource::default_value);
  CHECK(a.full);
  CHECK(a.effective_name() == "full");
  CHECK(a.describe().starts_with("security checks: full (auto: installed"));

  const auto b = resolve_security_checks(
      std::nullopt, std::nullopt, std::nullopt, build_tree);
  CHECK_FALSE(b.full);
  CHECK(b.effective_name() == "light");
  CHECK(b.describe()
        == "security checks: light (auto: no install marker; "
           "--security-checks full to force)");
  // light never claims a full verification
  CHECK(b.describe().find("SHA-256 verified") == std::string::npos);
  CHECK(a.describe() == "security checks: full (auto: installed gtopt)");

  // The marker path never appears (--version output ends up in bug
  // reports); it is only in the debug-level log.
  CHECK(a.describe().find("/p/m") == std::string::npos);
  CHECK(b.describe().find("/b/m") == std::string::npos);
  CHECK(b.describe().find('\n') == std::string::npos);

  // An explicit `auto` still follows the install.
  const auto c = resolve_security_checks(
      SecurityChecksMode::automatic, std::nullopt, std::nullopt, installed);
  CHECK(c.full);
  CHECK(c.source == SecurityChecksSource::command_line);
}

TEST_CASE("security_checks resolution: CLI > env > option > auto")  // NOLINT
{
  const InstallDetection installed {.installed = true};
  const InstallDetection build_tree {.installed = false};
  using M = SecurityChecksMode;
  using S = SecurityChecksSource;

  // option alone
  auto r =
      resolve_security_checks(std::nullopt, std::nullopt, M::full, build_tree);
  CHECK(r.full);
  CHECK(r.source == S::option);
  r = resolve_security_checks(std::nullopt, std::nullopt, M::light, installed);
  CHECK_FALSE(r.full);
  CHECK(r.source == S::option);

  // env beats option
  r = resolve_security_checks(std::nullopt, M::light, M::full, build_tree);
  CHECK_FALSE(r.full);
  CHECK(r.source == S::environment);
  r = resolve_security_checks(std::nullopt, M::full, M::light, build_tree);
  CHECK(r.full);

  // CLI beats env and option
  r = resolve_security_checks(M::full, M::light, M::light, build_tree);
  CHECK(r.full);
  CHECK(r.source == S::command_line);
  r = resolve_security_checks(M::light, M::full, M::full, installed);
  CHECK_FALSE(r.full);
  CHECK(r.source == S::command_line);
  CHECK(r.describe()
        == "security checks: light (from --security-checks; "
           "--security-checks full to force)");
  r = resolve_security_checks(M::full, std::nullopt, std::nullopt, installed);
  CHECK(r.describe() == "security checks: full (from --security-checks)");
}

TEST_CASE("security_checks process layers and environment")  // NOLINT
{
  const ScopedSecurityLayers layers;
  ScopedEnv env(std::string {k_security_checks_env}.c_str(), std::nullopt);

  // gtoptTests runs from the build tree: the default is light.
  set_security_checks_cli(std::nullopt);
  set_security_checks_option(std::nullopt);
  CHECK_FALSE(costly_security_checks_enabled());
  CHECK(effective_security_checks().source
        == SecurityChecksSource::default_value);

  set_security_checks_option(SecurityChecksMode::full);
  CHECK(costly_security_checks_enabled());
  CHECK(effective_security_checks().source == SecurityChecksSource::option);

  env.set("light");
  CHECK_FALSE(costly_security_checks_enabled());
  CHECK(effective_security_checks().source
        == SecurityChecksSource::environment);

  set_security_checks_cli(SecurityChecksMode::full);
  CHECK(costly_security_checks_enabled());
  CHECK(effective_security_checks().source
        == SecurityChecksSource::command_line);

  // An invalid environment value is ignored (warned), not fatal.
  set_security_checks_cli(std::nullopt);
  env.set("bogus");
  CHECK(security_checks_from_env() == std::nullopt);
  CHECK(costly_security_checks_enabled());  // the option (full) applies
  env.set("");
  CHECK(security_checks_from_env() == std::nullopt);
}

TEST_CASE("security_checks light keeps the build-id identity check")  // NOLINT
{
  // A record with build-id + SHA-256 (GTOPT_SOLVER_LIB_FULL_HASH=ON).
  const std::vector<LinkedLibraryRecord> records {
      {
          .soname = "libhighs.so.1",
          .build_id = "abcd",
          .sha256 = std::string(64, 'a'),
          .path = "/opt/highs/lib/libhighs.so.1",
      },
  };
  LoadedLibraryIdentity loaded {
      .path = "/opt/highs/lib/libhighs.so.1",
      .soname = "libhighs.so.1",
      .build_id = "abcd",
  };
  const PluginIntegrityPolicy policy {.mode = PluginCheckMode::error};

  SUBCASE("hash skipped on purpose: ok, reported as build-id only")
  {
    loaded.sha256_skipped = true;
    const auto d = check_solver_library_identity(
        "highs", &records, loaded, /*statically_linked=*/false, {}, policy);
    CHECK(d.verdict == IntegrityVerdict::ok);
    CHECK(d.status.find("sha256 skipped") != std::string::npos);
    CHECK(d.status.find("sha256 verified") == std::string::npos);
  }
  SUBCASE("full mode, hash computed and equal: sha256 verified")
  {
    loaded.sha256 = std::string(64, 'a');
    const auto d = check_solver_library_identity(
        "highs", &records, loaded, /*statically_linked=*/false, {}, policy);
    CHECK(d.verdict == IntegrityVerdict::ok);
    CHECK(d.status == "verified, sha256 verified");
  }
  SUBCASE("full mode, content differs: refused")
  {
    loaded.sha256 = std::string(64, 'b');
    const auto d = check_solver_library_identity(
        "highs", &records, loaded, /*statically_linked=*/false, {}, policy);
    CHECK(d.verdict == IntegrityVerdict::refuse);
  }
  SUBCASE("full mode, hash unreadable (not skipped): still a finding")
  {
    const auto d = check_solver_library_identity(
        "highs", &records, loaded, /*statically_linked=*/false, {}, policy);
    CHECK(d.verdict == IntegrityVerdict::refuse);
  }
  SUBCASE("light never accepts a different build-id")
  {
    loaded.sha256_skipped = true;
    loaded.build_id = "ffff";
    const auto d = check_solver_library_identity(
        "highs", &records, loaded, /*statically_linked=*/false, {}, policy);
    CHECK(d.verdict == IntegrityVerdict::refuse);
  }
}

TEST_CASE(
    "security_checks full: the plugin content hash is computed")  // NOLINT
{
  // The costly check itself: a full-file SHA-256 of the plugin file.
  const auto dir = gtopt::test::unique_test_dir("sc_hash");
  const auto file = dir / "libgtopt_solver_fake.so";
  std::ofstream(file, std::ios::binary) << "not really a plugin";
  CHECK(sha256_file(file) == sha256_hex("not really a plugin"));
  fs::remove_all(dir);
}
