// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_plugin_loader.cpp
 * @brief     PluginLoader<Kind>: closed-by-default dirs, location, ABI,
 *            missing entry point, build tag, discovery, policy
 *
 * Uses the fake table plugins built by test/CMakeLists.txt next to
 * gtoptTests (fake_plugins/libgtopt_faketable_{ok,badabi}.so).
 * TSan filter: gtoptTests -tc="PluginLoader*"
 */

#include <algorithm>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/closed_runtime.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/solver_registry.hpp>

#include "config_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

#ifdef __linux__
#  include <dlfcn.h>
#  include <link.h>
#  include <unistd.h>
#endif

using namespace gtopt;

extern "C"
{
struct gtopt_fake_table
{
  std::uint32_t abi;
  const char* name;
  int (*answer)();
};
}

namespace
{

namespace fs = std::filesystem;

struct FakeKind
{
  static constexpr std::string_view label = "fake plugin";
  static constexpr std::string_view prefix = "libgtopt_faketable_";
  using Entry = const gtopt_fake_table* (*)();
  static constexpr const char* entry_symbol = "gtopt_fake_table_v1";
  [[nodiscard]] static bool accepts(const gtopt_fake_table& t) noexcept
  {
    return t.abi == 7;
  }
};

/// Same plugin, an entry point it does not export.
struct MissingEntryKind : FakeKind
{
  static constexpr const char* entry_symbol = "gtopt_fake_table_v2";
};

/// Custom messages.
struct MessageKind : FakeKind
{
  [[nodiscard]] static std::string refusal_message(PluginLoadStage stage,
                                                   const fs::path& /*path*/,
                                                   std::string_view detail)
  {
    return std::format("custom {} {}", to_string(stage), detail);
  }
};

static_assert(PluginKind<FakeKind>);
static_assert(PluginTableKind<FakeKind>);

struct NoTableKind
{
  static constexpr std::string_view label = "x";
  static constexpr std::string_view prefix = "libx_";
};
static_assert(PluginKind<NoTableKind>);
static_assert(!PluginTableKind<NoTableKind>);

[[nodiscard]] fs::path fake_dir()
{
  return executable_directory() / "fake_plugins";
}

[[nodiscard]] fs::path fake(std::string_view which)
{
  return fake_dir() / std::format("libgtopt_faketable_{}.so", which);
}

constexpr PluginIntegrityPolicy warning_policy {
    .mode = PluginCheckMode::warning,
};
constexpr PluginIntegrityPolicy error_policy {
    .mode = PluginCheckMode::error,
};

}  // namespace

TEST_CASE("PluginLoader loads a versioned table")  // NOLINT
{
  if (!fs::exists(fake("ok"))) {
    MESSAGE("fake plugins not built here: skipped");
    return;
  }
  const auto t = PluginLoader<FakeKind>::load(fake("ok"), warning_policy);
  REQUIRE(t.has_value());
  CHECK((*t)->abi == 7);
  CHECK((*t)->answer() == 42);
  CHECK(std::string_view {(*t)->name} == "fake");
}

TEST_CASE("PluginLoader refuses")  // NOLINT
{
  if (!fs::exists(fake("ok"))) {
    MESSAGE("fake plugins not built here: skipped");
    return;
  }

  SUBCASE("an ABI mismatch")
  {
    const auto t = PluginLoader<FakeKind>::load(fake("badabi"), warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::abi_mismatch);
    CHECK(t.error().message.contains(k_plugin_refused_marker));
    CHECK(t.error().message.contains("libgtopt_faketable_badabi.so"));
  }

  SUBCASE("a missing entry point")
  {
    const auto t =
        PluginLoader<MissingEntryKind>::load(fake("ok"), warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::missing_symbol);
    CHECK(t.error().message.contains("gtopt_fake_table_v2"));
  }

  SUBCASE("another gtopt build (no build tag) under the error policy")
  {
    const auto t = PluginLoader<FakeKind>::load(fake("ok"), error_policy);
    REQUIRE_FALSE(t.has_value());
    // the build-id manifest is checked first, then the build tag
    CHECK((t.error().stage == PluginLoadStage::build_id
           || t.error().stage == PluginLoadStage::build_tag));
  }

  SUBCASE("a world-writable directory")
  {
    const auto dir = gtopt::test::unique_test_dir("plugin_loader_ww");
    const auto copy = dir / "libgtopt_faketable_ok.so";
    fs::copy_file(fake("ok"), copy);
    fs::permissions(dir, fs::perms::all);
    const auto t = PluginLoader<FakeKind>::load(copy, warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::insecure_location);
    CHECK(t.error().message.contains("world-writable"));
    fs::permissions(dir, fs::perms::owner_all);
    fs::remove_all(dir);
  }

  SUBCASE("a file that is not a shared library")
  {
    const auto dir = gtopt::test::unique_test_dir("plugin_loader_notelf");
    fs::permissions(dir, fs::perms::owner_all);
    const auto bad = dir / "libgtopt_faketable_bad.so";
    std::ofstream(bad) << "not an ELF";
    const auto t = PluginLoader<FakeKind>::load(bad, warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::open);
    fs::remove_all(dir);
  }

  SUBCASE("custom messages")
  {
    const auto t =
        PluginLoader<MessageKind>::load(fake("badabi"), warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().message == "custom abi_mismatch ABI mismatch");
  }
}

TEST_CASE("PluginLoader refuses an external plugin directory")  // NOLINT
{
  // $GTOPT_PLUGIN_DIR outside gtopt's own tree is not searched unless
  // external plugins are allowed (closed by default, #798).
  const auto outside = gtopt::test::unique_test_dir("plugin_loader_ext");
  const fs::path root = executable_directory();
  const std::vector<fs::path> defaults {root / "plugins"};

  const auto closed = select_plugin_dirs(
      outside.string(), defaults, root, /*allow_external=*/false);
  CHECK(std::ranges::find(closed.dirs, outside) == closed.dirs.end());
  CHECK(std::ranges::find(closed.refused, outside) != closed.refused.end());

  const auto open = select_plugin_dirs(
      outside.string(), defaults, root, /*allow_external=*/true);
  CHECK(std::ranges::find(open.dirs, outside) != open.dirs.end());
  CHECK(std::ranges::find(open.external, outside) != open.external.end());
  fs::remove_all(outside);
}

TEST_CASE("PluginLoader discovery")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("plugin_loader_disc");
  std::ofstream(dir / "libgtopt_faketable_a.so") << "x";
  std::ofstream(dir / "libgtopt_faketable_b.so") << "x";
  std::ofstream(dir / "libgtopt_other_c.so") << "x";
  std::ofstream(dir / "libgtopt_faketable_d.txt") << "x";
  fs::create_directory(dir / "libgtopt_faketable_dir.so");

  std::vector<std::string> searched;
  auto found = PluginLoader<FakeKind>::discover(dir, {}, &searched);
  CHECK(found.size() == 2);
  REQUIRE(searched.size() == 1);
  CHECK(searched[0] == fs::weakly_canonical(dir).string());

  // already known paths are skipped
  const std::vector<fs::path> known {found.front()};
  CHECK(PluginLoader<FakeKind>::discover(dir, known).size() == 1);

  // a missing directory is searched (recorded) but empty
  std::vector<std::string> searched2;
  CHECK(PluginLoader<FakeKind>::discover(dir / "nope", {}, &searched2).empty());
  CHECK(searched2.size() == 1);
  fs::remove_all(dir);
}

TEST_CASE("PluginLoader policy and messages")  // NOLINT
{
  SUBCASE("the CLI override wins over the environment, SolverRegistry agrees")
  {
    set_plugin_check_mode(PluginCheckMode::error);
    auto [mode, source] = effective_plugin_check();
    if (source != PluginCheckSource::plugin_trust_strict) {
      CHECK(mode == PluginCheckMode::error);
      CHECK(source == PluginCheckSource::command_line);
      CHECK(plugin_check_policy().mode == PluginCheckMode::error);
      CHECK(SolverRegistry::plugin_check_policy().mode
            == PluginCheckMode::error);
    }
    SolverRegistry::set_plugin_check_mode(PluginCheckMode::warning);
    CHECK(SolverRegistry::effective_plugin_check() == effective_plugin_check());
    set_plugin_check_mode(std::nullopt);
    CHECK(effective_plugin_check().second != PluginCheckSource::command_line);
  }

  SUBCASE("default refusal messages")
  {
    const fs::path p {"/x/libgtopt_y.so"};
    CHECK(default_plugin_refusal(
              "z plugin", PluginLoadStage::insecure_location, p, "why")
          == std::format("z plugin /x/libgtopt_y.so {}: why",
                         k_plugin_refused_marker));
    CHECK(default_plugin_refusal("z plugin", PluginLoadStage::open, p, "e")
          == "z plugin /x/libgtopt_y.so: e");
    CHECK(default_plugin_refusal(
              "z plugin", PluginLoadStage::missing_symbol, p, "sym")
          == "z plugin /x/libgtopt_y.so: missing entry point sym");
  }

  SUBCASE("stage names")
  {
    CHECK(to_string(PluginLoadStage::sealed_listing) == "sealed_listing");
    CHECK(to_string(PluginLoadStage::insecure_location) == "insecure_location");
    CHECK(to_string(PluginLoadStage::build_id) == "build_id");
    CHECK(to_string(PluginLoadStage::open) == "open");
    CHECK(to_string(PluginLoadStage::missing_symbol) == "missing_symbol");
    CHECK(to_string(PluginLoadStage::abi_mismatch) == "abi_mismatch");
    CHECK(to_string(PluginLoadStage::build_tag) == "build_tag");
  }

  SUBCASE("not sealed: no listing problem")
  {
    CHECK(plugin_load::sealed_listing_problem("/nowhere/libx.so").empty());
  }
}

TEST_CASE("plugin_load::open closes the verify→dlopen race on Linux")  // NOLINT
{
#ifndef __linux__
  MESSAGE("the fd-based open is Linux-only: skipped");
  return;
#else
  if (!fs::exists(fake("ok"))) {
    MESSAGE("fake plugins not built here: skipped");
    return;
  }

  SUBCASE("snapshot then open: the pinned descriptor loads and dlsyms")
  {
    const auto path = fake("ok");
    const auto before = plugin_load::snapshot_plugin_file(path);
    REQUIRE(before.valid);
    const auto h = plugin_load::open(path, before);
    REQUIRE(h.has_value());
    const auto entry = plugin_load::symbol<const gtopt_fake_table* (*)()>(
        *h, "gtopt_fake_table_v1");
    REQUIRE(entry != nullptr);
    // Guard every hop: the analyzer does not treat REQUIRE as a barrier.
    const auto* table = entry != nullptr ? entry() : nullptr;
    REQUIRE(table != nullptr);
    CHECK((table != nullptr && table->answer != nullptr
           && table->answer() == 42));
    // gtopt never dlcloses plugin handles (solver_registry.cpp) — the
    // test process exits with this one mapped, like every registered one.
  }

  SUBCASE("the link-map name is /proc/<pid>/fd/<n>, never /proc/self/fd")
  {
    // gdb resolves link-map names inside its own process: /proc/self/fd
    // there is gdb's event pipe and it blocked forever (1.4.0).
    const auto path = fake("ok");
    const auto h =
        plugin_load::open(path, plugin_load::snapshot_plugin_file(path));
    REQUIRE(h.has_value());
    struct link_map* lm = nullptr;
    REQUIRE(::dlinfo(*h, RTLD_DI_LINKMAP, static_cast<void*>(&lm)) == 0);
    REQUIRE(lm != nullptr);
    const std::string name = lm != nullptr && lm->l_name != nullptr
        ? std::string {lm->l_name}
        : std::string {};
    CHECK(name.starts_with(std::format("/proc/{}/fd/", ::getpid())));
    CHECK_FALSE(name.starts_with("/proc/self/"));
    // The name still resolves to the plugin file (identity checks).
    std::error_code ec;
    CHECK(fs::canonical(name, ec) == fs::canonical(path));
  }

  SUBCASE("no snapshot: the historic by-path compat path still loads")
  {
    const auto h = plugin_load::open(fake("ok"));
    REQUIRE(h.has_value());
  }

  SUBCASE("a file swapped between the checks and the dlopen is refused")
  {
    // The audit's P1 (TOCTOU): the pre-load checks read inode A; the
    // attacker atomically renames B over the path; the dlopen must NOT
    // get B.  The snapshot comparison refuses before any code of B runs.
    const auto dir = gtopt::test::unique_test_dir("plugin_loader_toctou");
    fs::permissions(dir, fs::perms::owner_all);
    const auto plugin = dir / "libgtopt_faketable_ok.so";
    fs::copy_file(fake("ok"), plugin);
    const auto before = plugin_load::snapshot_plugin_file(plugin);
    REQUIRE(before.valid);

    // Atomic swap (rename = new inode at the same path).
    const auto swapped = dir / "swapped.so";
    fs::copy_file(fake("badabi"), swapped);
    fs::rename(swapped, plugin);

    const auto h = plugin_load::open(plugin, before);
    REQUIRE_FALSE(h.has_value());
    CHECK(h.error().detail.contains("replaced while it was being checked"));
    fs::remove_all(dir);
  }

  SUBCASE("the snapshot of a missing or non-regular file is invalid")
  {
    const auto dir = gtopt::test::unique_test_dir("plugin_loader_snap");
    CHECK_FALSE(plugin_load::snapshot_plugin_file(dir / "nope.so").valid);
    fs::create_directory(dir / "adir.so");
    CHECK_FALSE(plugin_load::snapshot_plugin_file(dir / "adir.so").valid);
    fs::remove_all(dir);
  }
#endif
}

TEST_CASE(  // NOLINT
    "PluginLoader applies plugin trust, allow-list and run policy to every "
    "kind [regression]")
{
  // #1214: the NLP, sparse LU and oracle loaders (PluginLoader)
  // skipped --plugin-trust strict, $GTOPT_PLUGIN_ALLOWLIST and the signed
  // run policy that every solver plugin goes through.  A non-ELF file
  // reaches dlopen (stage `open`) only when every admission check passes.
  using gtopt::test::config::ScopedEnv;
  const auto dir = gtopt::test::unique_test_dir("plugin_loader_trust");
  fs::permissions(dir, fs::perms::owner_all);
  const auto plugin = dir / "libgtopt_faketable_trust.so";
  std::ofstream(plugin) << "not an ELF";
  fs::permissions(plugin, fs::perms::owner_read | fs::perms::owner_write);
  const ScopedEnv no_allow {std::string {k_plugin_allowlist_env}.c_str(),
                            std::nullopt};
  const ScopedEnv trust {"GTOPT_PLUGIN_TRUST", std::nullopt};

  SUBCASE("standard mode: admitted, dlopen refuses the file")
  {
    const auto t = PluginLoader<FakeKind>::open(plugin, warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::open);
  }

#if GTOPT_PLATFORM_POSIX
  SUBCASE("strict: a group-writable plugin is refused before dlopen")
  {
    trust.set("strict");
    fs::permissions(plugin, fs::perms::group_write, fs::perm_options::add);
    const auto t = PluginLoader<FakeKind>::open(plugin, warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::trust);
    CHECK(t.error().message.contains("strict"));
    CHECK(t.error().message.contains(k_plugin_refused_marker));
    fs::permissions(plugin, fs::perms::group_write, fs::perm_options::remove);
    // The same file, owner-only: strict admits it.
    const auto ok = PluginLoader<FakeKind>::open(plugin, warning_policy);
    REQUIRE_FALSE(ok.has_value());
    CHECK(ok.error().stage == PluginLoadStage::open);
  }
#endif

  SUBCASE("an allow-list that does not list the plugin refuses it")
  {
    const auto list = dir / "allow.sha256";
    std::ofstream(list) << std::string(64, '0') << "  "
                        << plugin.filename().string() << "\n";
    const ScopedEnv allow {std::string {k_plugin_allowlist_env}.c_str(),
                           list.string()};
    const auto t = PluginLoader<FakeKind>::open(plugin, warning_policy);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::trust);
    CHECK(t.error().message.contains("allow-list"));

    // Listed by its real hash: admitted (dlopen then refuses the text).
    const auto listed = dir / "allow_ok.sha256";
    std::ofstream(listed) << sha256_file(plugin) << "  "
                          << plugin.filename().string() << "\n";
    allow.set(listed.string());
    const auto ok = PluginLoader<FakeKind>::open(plugin, warning_policy);
    REQUIRE_FALSE(ok.has_value());
    CHECK(ok.error().stage == PluginLoadStage::open);
  }

  SUBCASE("the admission hook (signed run policy) is consulted")
  {
    // libgtopt registers PolicyGuard's plugin rule at static init.
    const auto previous = plugin_admission_hook();
    CHECK(previous != nullptr);
    set_plugin_admission_hook(
        [](const fs::path& p) -> std::expected<void, std::string>
        { return std::unexpected("policy refuses " + p.filename().string()); });
    const auto t = PluginLoader<FakeKind>::open(plugin, warning_policy);
    set_plugin_admission_hook(previous);
    REQUIRE_FALSE(t.has_value());
    CHECK(t.error().stage == PluginLoadStage::trust);
    CHECK(t.error().message.contains("policy refuses"));
  }

  fs::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "plugin_load::origin_dependency_problem admits $ORIGIN preloads on the "
    "plugin's terms [regression]")
{
  // #1214: plugin_load::open dlopened the libraries a plugin finds via
  // $ORIGIN (libhighs.so.1 beside the HiGHS plugin) with no check at all:
  // their constructors ran before anything was verified.  Each one now
  // passes the plugin's own location rule and, under --plugin-trust
  // strict, its ownership rule; `open` refuses the plugin otherwise.
#if !GTOPT_PLATFORM_POSIX
  MESSAGE("POSIX permission bits: skipped");
#else
  using gtopt::test::config::ScopedEnv;
  const ScopedEnv trust {"GTOPT_PLUGIN_TRUST", std::nullopt};
  const auto dir = gtopt::test::unique_test_dir("plugin_loader_origin_dep");
  fs::permissions(dir, fs::perms::owner_all);
  const auto dep = dir / "libdep.so.1";
  std::ofstream(dep) << "a dependency";
  fs::permissions(dep, fs::perms::owner_read | fs::perms::owner_write);

  SUBCASE("an owner-only dependency is admitted, standard and strict")
  {
    CHECK(plugin_load::origin_dependency_problem(dep).empty());
    trust.set("strict");
    CHECK(plugin_load::origin_dependency_problem(dep).empty());
  }

  SUBCASE("a world-writable dependency file is refused")
  {
    fs::permissions(dep, fs::perms::others_write, fs::perm_options::add);
    const auto why = plugin_load::origin_dependency_problem(dep);
    CHECK(why.contains("world-writable"));
    fs::permissions(dep, fs::perms::others_write, fs::perm_options::remove);
  }

  SUBCASE("a dependency in a world-writable directory is refused")
  {
    fs::permissions(dir, fs::perms::all);
    const auto why = plugin_load::origin_dependency_problem(dep);
    fs::permissions(dir, fs::perms::owner_all);
    CHECK(why.contains("world-writable"));
  }

  SUBCASE("strict: a group-writable dependency is refused")
  {
    fs::permissions(dep, fs::perms::group_write, fs::perm_options::add);
    CHECK(plugin_load::origin_dependency_problem(dep).empty());
    trust.set("strict");
    const auto why = plugin_load::origin_dependency_problem(dep);
    CHECK(why.contains("strict"));
    CHECK(why.contains("group"));
    fs::permissions(dep, fs::perms::group_write, fs::perm_options::remove);
  }

  fs::remove_all(dir);
#endif
}
