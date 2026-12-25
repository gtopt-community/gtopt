// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_oracle_plugin.cpp
 * @brief     load_oracle_plugin: the oracle kind on PluginLoader, ABI
 *            refusal, closed-by-default search path
 *
 * Uses the fake oracle tables built by test/CMakeLists.txt next to
 * gtoptTests (fake_plugins/libgtopt_oracle_{fake,fakebadabi}.so).  The
 * real plugin (gtopt-stability's libgtopt_oracle_stability.so) is
 * loaded through the same function by gtopt-stability's tests.
 */

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/oracle_plugin.hpp>
#include <gtopt/process_util.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] fs::path oracle_fake_dir()
{
  return executable_directory() / "fake_plugins";
}

/// The fakes carry no build tag nor build-id manifest: warning policy.
struct WarningPolicy
{
  WarningPolicy() { set_plugin_check_mode(PluginCheckMode::warning); }
  WarningPolicy(const WarningPolicy&) = delete;
  WarningPolicy& operator=(const WarningPolicy&) = delete;
  WarningPolicy(WarningPolicy&&) = delete;
  WarningPolicy& operator=(WarningPolicy&&) = delete;
  ~WarningPolicy() { set_plugin_check_mode(std::nullopt); }
};

/// Sets an environment variable for a scope (restores the old value).
class ScopedEnv
{
public:
  ScopedEnv(const char* name, const char* value)
      : m_name_(name)
  {
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    if (const char* old = std::getenv(name); old != nullptr) {
      m_old_ = old;
    }
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    ::setenv(name, value, 1);
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;
  ScopedEnv(ScopedEnv&&) = delete;
  ScopedEnv& operator=(ScopedEnv&&) = delete;
  ~ScopedEnv()
  {
    if (m_old_) {
      // NOLINTNEXTLINE(concurrency-mt-unsafe)
      ::setenv(m_name_, m_old_->c_str(), 1);
    } else {
      // NOLINTNEXTLINE(concurrency-mt-unsafe)
      ::unsetenv(m_name_);
    }
  }

private:
  const char* m_name_;
  std::optional<std::string> m_old_ {};
};

}  // namespace

TEST_CASE("load_oracle_plugin: a table, an ABI mismatch, none")  // NOLINT
{
  if (!fs::exists(oracle_fake_dir() / "libgtopt_oracle_fake.so")) {
    MESSAGE("fake oracle plugins not built here: skipped");
    return;
  }
  const WarningPolicy policy;
  const std::vector<fs::path> dirs {oracle_fake_dir()};

  SUBCASE("the table")
  {
    const auto p = load_oracle_plugin("fake", dirs);
    REQUIRE(p.has_value());
    CHECK(p->ops->abi == GTOPT_ORACLE_ABI);
    CHECK(p->ops->struct_size == sizeof(gtopt_oracle_ops));
    CHECK(std::string_view {p->ops->name} == "fake");
    CHECK(std::string_view {p->ops->version()} == "fake-1");
    CHECK(p->path.filename() == "libgtopt_oracle_fake.so");
  }
  SUBCASE("another ABI is refused")
  {
    const auto p = load_oracle_plugin("fakebadabi", dirs);
    REQUIRE_FALSE(p.has_value());
    REQUIRE(p.error().refusals.size() == 1);
    CHECK(p.error().refusals.front().stage == PluginLoadStage::abi_mismatch);
    CHECK(p.error().message.contains("libgtopt_oracle_fakebadabi.so"));
  }
  SUBCASE("a table smaller than the struct is refused before any op")
  {
    // The struct_size gate (audit 2026-12, P1): right abi, but the table
    // does not reach every op — refused at the same ABI stage, and the
    // truncated op pointers are never dereferenced.
    const auto p = load_oracle_plugin("faketrunc", dirs);
    REQUIRE_FALSE(p.has_value());
    REQUIRE(p.error().refusals.size() == 1);
    CHECK(p.error().refusals.front().stage == PluginLoadStage::abi_mismatch);
    CHECK(p.error().message.contains("libgtopt_oracle_faketrunc.so"));
  }
  SUBCASE("not found: the directories searched")
  {
    const auto p = load_oracle_plugin("none", dirs);
    REQUIRE_FALSE(p.has_value());
    CHECK(p.error().refusals.empty());
    CHECK(p.error().message.contains("libgtopt_oracle_none.so not found"));
    CHECK(p.error().searched == dirs);
  }
}

TEST_CASE("oracle ops struct_size: the host version-gates every op")  // NOLINT
{
  using Kind = StabilityOracleKind;

  // A fully-initialised table (every op nullptr) with a few fields set —
  // designated initialisers would trip -Wmissing-field-initializers.
  const auto make_ops = [](size_t struct_size, uint32_t abi, const char* name)
  {
    gtopt_oracle_ops t {};
    t.struct_size = struct_size;
    t.abi = abi;
    t.name = name;
    return t;
  };

  SUBCASE("a full table is accepted")
  {
    const auto t = make_ops(sizeof(gtopt_oracle_ops), GTOPT_ORACLE_ABI, "fake");
    CHECK(Kind::accepts(t));
  }

  SUBCASE("a v1 table (abi as the first word) is refused, never called")
  {
    // What a pre-struct_size plugin looks like to this host: its first
    // word was its `abi` (1), which reads as a tiny struct_size.  The
    // gate fires before any op pointer is dereferenced.
    const auto t = make_ops(1, 1, "stability");  // 1: a v1 table's abi word
    CHECK_FALSE(Kind::accepts(t));
  }

  SUBCASE("a table cut before its last op is refused, not partially used")
  {
    // struct_size reaching `solve` but not its end: this host uses every
    // op, so the table is refused as a whole instead of calling through
    // an uninitialised pointer.  A future host that does not call `solve`
    // would accept exactly this size and gate `solve` on
    // struct_size >= offsetof(gtopt_oracle_ops, solve) + sizeof(solve).
    const auto t =
        make_ops(offsetof(gtopt_oracle_ops, solve), GTOPT_ORACLE_ABI, "fake");
    CHECK_FALSE(Kind::accepts(t));
    CHECK(offsetof(gtopt_oracle_ops, solve) + sizeof(decltype(t.solve))
          == sizeof(gtopt_oracle_ops));
  }

  SUBCASE("the version field is leading: even a hostile zero table is refused")
  {
    const gtopt_oracle_ops t {};
    CHECK_FALSE(Kind::accepts(t));
  }
}

TEST_CASE("load_oracle_plugin: closed by default")  // NOLINT
{
  // A $GTOPT_PLUGIN_DIR outside gtopt's own tree is not searched unless
  // external plugins are allowed (#798).
  const auto outside = gtopt::test::unique_test_dir("oracle_plugin_ext");
  fs::permissions(outside, fs::perms::owner_all);
  const auto has_fake =
      fs::exists(oracle_fake_dir() / "libgtopt_oracle_fake.so");
  if (has_fake) {
    fs::copy_file(oracle_fake_dir() / "libgtopt_oracle_fake.so",
                  outside / "libgtopt_oracle_extfake.so");
  }
  const ScopedEnv dir_env {"GTOPT_PLUGIN_DIR", outside.c_str()};
  const auto in = [&](const std::vector<fs::path>& dirs)
  {
    return std::ranges::any_of(
        dirs,
        [&](const fs::path& d)
        { return fs::weakly_canonical(d) == fs::weakly_canonical(outside); });
  };
  {
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "0"};
    CHECK_FALSE(in(oracle_plugin_dirs()));
    if (has_fake) {
      const WarningPolicy policy;
      const auto p = load_oracle_plugin("extfake");
      REQUIRE_FALSE(p.has_value());
      CHECK(p.error().message.contains("not found"));
    }
  }
  {
    const ScopedEnv allow {"GTOPT_ALLOW_EXTERNAL_PLUGINS", "1"};
    CHECK(in(oracle_plugin_dirs()));
    if (has_fake) {
      const WarningPolicy policy;
      const auto p = load_oracle_plugin("extfake");
      REQUIRE(p.has_value());
      CHECK(std::string_view {p->ops->name} == "fake");
    }
  }
  fs::remove_all(outside);
}

TEST_CASE(  // NOLINT
    "load_oracle_plugin: the name is one plain component [regression]")
{
  // #1214: `name` was pasted into the file name, so "../x"
  // reached a library outside the plugin directories.
  const auto dir = gtopt::test::unique_test_dir("oracle_name");
  const std::vector<std::filesystem::path> dirs {dir};
  for (const std::string_view bad :
       {"../evil", "a/b", "/abs", "..", "", "x\\y", "x.y"})
  {
    CAPTURE(bad);
    const auto r = gtopt::load_oracle_plugin(bad, dirs);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.contains("invalid stability oracle name"));
    CHECK(r.error().searched.empty());
  }
  // A plain name is searched (and not found here).
  const auto r = gtopt::load_oracle_plugin("plain_name-1", dirs);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().searched.size() == 1);
  std::filesystem::remove_all(dir);
}
