// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sealed_loader.cpp
 * @brief     Sealed gtopt: plugins are loaded only after verification
 *            against the signed install manifest, from the verified fd
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The loadable test library is a copy of the shared zlib this process
 * already uses (any ELF shared object will do); the tests skip when zlib
 * is linked statically.
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>

#include <dlfcn.h>
#include <doctest/doctest.h>
#include <gtopt/install_manifest.hpp>
#include <gtopt/platform/posix_io.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/solver_registry.hpp>
#include <link.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "log_capture.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
namespace fs = std::filesystem;

namespace
{

/// The shared zlib of this process, or "" when it is linked statically.
fs::path sealed_test_shared_zlib()
{
  Dl_info info {};
  // dladdr takes the address of any symbol; POSIX allows the
  // function-to-object pointer conversion.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
  if (::dladdr(reinterpret_cast<void*>(&zlibVersion), &info) == 0
      || info.dli_fname == nullptr)
  {
    return {};
  }
  const fs::path lib {info.dli_fname};
  if (!lib.filename().string().contains(".so")) {
    return {};
  }
  std::error_code ec;
  auto canon = fs::canonical(lib, ec);
  return ec ? fs::path {} : canon;
}

/// A private install prefix holding `lib/gtopt/plugins/<name>`, a copy of
/// the shared zlib, with the trusted file list of a manifest that lists
/// it (digest computed here).
struct SealedTestInstall
{
  fs::path prefix {};
  fs::path plugin {};
  sealed::TrustedFiles trusted {};

  [[nodiscard]] static std::optional<SealedTestInstall> make(
      std::string_view tag, std::string_view name = "libgtopt_solver_zt.so")
  {
    const auto zlib = sealed_test_shared_zlib();
    if (zlib.empty()) {
      return std::nullopt;
    }
    SealedTestInstall t;
    t.prefix = fs::canonical(gtopt::test::unique_test_dir(tag));
    fs::permissions(t.prefix, fs::perms(0755));
    // The private test TMPDIR chain (gtopt-tests-*/gtoptTests/...) may
    // be group-writable under a 002 umask: tighten the test's own dirs.
    for (auto d = t.prefix.parent_path();
         d != d.root_path() && d.filename().string().starts_with("gtopt");
         d = d.parent_path())
    {
      std::error_code ec;
      fs::permissions(d,
                      fs::perms::group_write | fs::perms::others_write,
                      fs::perm_options::remove,
                      ec);
    }
    const auto dir = t.prefix / "lib" / "gtopt" / "plugins";
    fs::create_directories(dir);
    for (auto d = dir; d != t.prefix; d = d.parent_path()) {
      fs::permissions(d, fs::perms(0755));
    }
    t.plugin = dir / name;
    fs::copy_file(zlib, t.plugin, fs::copy_options::overwrite_existing);
    fs::permissions(t.plugin, fs::perms(0644));
    t.trusted.manifest = t.prefix / "share" / "gtopt" / "install-manifest.json";
    t.trusted.prefix = t.prefix;
    t.trusted.signature = "unsigned";
    t.trusted.sha256.emplace(t.plugin, sha256_file_hex(t.plugin).value_or(""));
    if (const auto why = sealed::path_security_problem(t.plugin, ::geteuid());
        !why.empty())
    {
      // A directory above the test dir that the test does not own.
      MESSAGE("sealed loader test skipped: " << why);
      return std::nullopt;
    }
    return t;
  }
};

/// Restores sealed mode and the trusted file list at scope exit.
struct SealedLoaderGuard
{
  explicit SealedLoaderGuard(std::optional<sealed::TrustedFiles> files)
  {
    sealed::set_active_for_testing(/*on=*/true);
    sealed::set_trusted_files_for_testing(std::move(files));
  }
  SealedLoaderGuard(const SealedLoaderGuard&) = delete;
  SealedLoaderGuard& operator=(const SealedLoaderGuard&) = delete;
  SealedLoaderGuard(SealedLoaderGuard&&) = delete;
  SealedLoaderGuard& operator=(SealedLoaderGuard&&) = delete;
  ~SealedLoaderGuard()
  {
    sealed::set_trusted_files_for_testing(std::nullopt);
    sealed::set_active_for_testing(/*on=*/false);
  }
};

bool sealed_test_contains(const std::string& text, std::string_view what)
{
  return text.contains(what);
}

void sealed_test_write(const fs::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

}  // namespace

TEST_CASE("sealed loader: a listed, well-owned plugin loads")  // NOLINT
{
  auto t = SealedTestInstall::make("sealed_ok");
  if (!t) {
    MESSAGE("zlib is linked statically: no shared library to copy");
    return;
  }
  auto handle = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
  REQUIRE_MESSAGE(handle.has_value(), handle.error_or(""));
  CHECK(::dlsym(*handle, "zlibVersion") != nullptr);

  auto file = sealed::open_verified(t->plugin, t->trusted, ::geteuid());
  REQUIRE(file.has_value());
  CHECK(file->sha256() == *t->trusted.digest_of(t->plugin));
  CHECK(file->proc_path()
        == std::format("/proc/{}/fd/{}", ::getpid(), file->fd()));
  CHECK(platform::proc_fd_path(7) == std::format("/proc/{}/fd/7", ::getpid()));

  // The verified object's link-map name: /proc/<pid>/fd/<n>, which gdb
  // resolves in the inferior (never /proc/self/fd: gdb's own fds).
  struct link_map* lm = nullptr;
  REQUIRE(::dlinfo(*handle, RTLD_DI_LINKMAP, static_cast<void*>(&lm)) == 0);
  const std::string name = lm != nullptr && lm->l_name != nullptr
      ? std::string {lm->l_name}
      : std::string {};
  CHECK(name.starts_with(std::format("/proc/{}/fd/", ::getpid())));
}

TEST_CASE("sealed loader: a wrong hash is refused")  // NOLINT
{
  auto t = SealedTestInstall::make("sealed_hash");
  if (!t) {
    return;
  }
  t->trusted.sha256[t->plugin] = std::string(64, '0');
  auto handle = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
  REQUIRE_FALSE(handle.has_value());
  CHECK(sealed_test_contains(handle.error(), "SHA-256"));

  SUBCASE("the content changed after the manifest was written")
  {
    t->trusted.sha256[t->plugin] = sha256_file_hex(t->plugin).value_or("");
    std::ofstream(t->plugin, std::ios::binary | std::ios::app) << 'x';
    auto again = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
    REQUIRE_FALSE(again.has_value());
    CHECK(sealed_test_contains(again.error(), "differs"));
  }
}

TEST_CASE("sealed loader: an unlisted plugin is refused")  // NOLINT
{
  auto t = SealedTestInstall::make("sealed_unlisted");
  if (!t) {
    return;
  }
  const auto other = t->plugin.parent_path() / "libgtopt_solver_other.so";
  fs::copy_file(t->plugin, other);
  fs::permissions(other, fs::perms(0644));
  auto handle = sealed::dlopen_verified(other, t->trusted, RTLD_NOW);
  REQUIRE_FALSE(handle.has_value());
  CHECK(sealed_test_contains(handle.error(), "not listed"));
  CHECK(t->trusted.digest_of(other) == nullptr);
}

TEST_CASE("sealed loader: symlinks and loose modes are refused")  // NOLINT
{
  auto t = SealedTestInstall::make("sealed_modes");
  if (!t) {
    return;
  }
  const auto euid = ::geteuid();

  SUBCASE("a symlinked plugin")
  {
    const auto link = t->plugin.parent_path() / "libgtopt_solver_link.so";
    fs::create_symlink(t->plugin, link);
    // Listed under the link name with the right digest: still refused.
    t->trusted.sha256.emplace(link, *t->trusted.digest_of(t->plugin));
    CHECK(sealed_test_contains(sealed::path_security_problem(link, euid),
                               "symbolic link"));
    CHECK_FALSE(
        sealed::dlopen_verified(link, t->trusted, RTLD_NOW).has_value());
  }

  SUBCASE("a symlinked directory above the plugin")
  {
    const auto linked_dir = t->prefix / "linked";
    fs::create_directory_symlink(t->plugin.parent_path(), linked_dir);
    const auto via = linked_dir / t->plugin.filename();
    t->trusted.sha256.emplace(via, *t->trusted.digest_of(t->plugin));
    CHECK(sealed_test_contains(sealed::path_security_problem(via, euid),
                               "symbolic link"));
    CHECK_FALSE(sealed::dlopen_verified(via, t->trusted, RTLD_NOW).has_value());
  }

  SUBCASE("a group-writable plugin")
  {
    fs::permissions(t->plugin, fs::perms(0664));
    CHECK(sealed_test_contains(sealed::path_security_problem(t->plugin, euid),
                               "group"));
    CHECK_FALSE(
        sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW).has_value());
  }

  SUBCASE("a world-writable plugin")
  {
    fs::permissions(t->plugin, fs::perms(0646));
    CHECK(sealed_test_contains(sealed::path_security_problem(t->plugin, euid),
                               "others"));
  }

  SUBCASE("a group-writable directory above the plugin")
  {
    fs::permissions(t->plugin.parent_path(), fs::perms(0775));
    CHECK(sealed_test_contains(sealed::path_security_problem(t->plugin, euid),
                               "directory"));
    CHECK_FALSE(
        sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW).has_value());
    fs::permissions(t->plugin.parent_path(), fs::perms(0755));
  }

  SUBCASE("a plugin owned by another user")
  {
    // The check runs for a different euid: the file's owner is then
    // neither root nor "the user gtopt runs as".
    if (euid != 0) {
      CHECK(sealed_test_contains(
          sealed::path_security_problem(t->plugin, euid + 1), "owned by"));
    }
  }

  SUBCASE("not a regular file")
  {
    CHECK(sealed_test_contains(
        sealed::path_security_problem(t->plugin.parent_path(), euid),
        "regular file"));
  }
}

TEST_CASE("sealed loader: a plugin swapped after verification")  // NOLINT
{
  auto t = SealedTestInstall::make("sealed_swap");
  if (!t) {
    return;
  }
  auto file = sealed::open_verified(t->plugin, t->trusted, ::geteuid());
  REQUIRE(file.has_value());

  // Replace the file (new inode, atomic rename) after the check ...
  const auto evil = t->plugin.parent_path() / "evil.tmp";
  sealed_test_write(evil, "not an ELF file: must never be loaded\n");
  fs::permissions(evil, fs::perms(0644));
  fs::rename(evil, t->plugin);
  // ... a load by path would now see the swapped file ...
  void* by_path = ::dlopen(t->plugin.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(by_path == nullptr);
  // ... the load from the verified descriptor gets the verified content.
  auto handle = sealed::dlopen_fd(*file, RTLD_NOW | RTLD_LOCAL);
  REQUIRE_MESSAGE(handle.has_value(), handle.error_or(""));
  CHECK(::dlsym(*handle, "zlibVersion") != nullptr);

  SUBCASE("and a fresh verification refuses the swapped file")
  {
    auto again = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
    REQUIRE_FALSE(again.has_value());
    CHECK(sealed_test_contains(again.error(), "differs"));
  }
}

TEST_CASE("sealed loader: dlopen companions")  // NOLINT
{
  CHECK(sealed::dlopen_companions("libhighs.so.1")
        == std::vector<std::string_view> {"libhighs_extras.so"});
  CHECK(sealed::dlopen_companions("libhighs.so.1.16.1").size() == 1);
  CHECK(sealed::dlopen_companions("libhighs_extras.so").empty());
  CHECK(sealed::dlopen_companions("libgtopt_solver_highs.so").empty());
  CHECK(sealed::dlopen_companions("libz.so.1").empty());

  // A listed companion is verified and loaded with libhighs: a tampered
  // one refuses the load; an installed but unlisted one refuses it too
  // (#1214); a companion that is not installed is skipped.
  auto t = SealedTestInstall::make("sealed_companion", "libhighs.so.1");
  if (!t) {
    MESSAGE("zlib is linked statically: no shared library to copy");
    return;
  }
  const auto extras = t->plugin.parent_path() / "libhighs_extras.so";
  fs::copy_file(t->plugin, extras, fs::copy_options::overwrite_existing);
  fs::permissions(extras, fs::perms(0644));

  SUBCASE("installed but unlisted companion: refused [regression]")
  {
    // Before #1214 this only logged at DEBUG, and libhighs's own
    // dlopen("libhighs_extras.so") then mapped it unverified.
    auto h = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
    REQUIRE_FALSE(h.has_value());
    CHECK(sealed_test_contains(h.error(), "libhighs_extras.so"));
    CHECK(sealed_test_contains(h.error(), "not listed"));
  }
  SUBCASE("no companion installed: libhighs still loads")
  {
    fs::remove(extras);
    auto h = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
    CHECK_MESSAGE(h.has_value(), h.error_or(""));
  }
  SUBCASE("listed companion with a wrong hash: refused")
  {
    t->trusted.sha256.emplace(extras, std::string(64, '0'));
    auto h = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
    REQUIRE_FALSE(h.has_value());
    CHECK(sealed_test_contains(h.error(), "companion libhighs_extras.so"));
  }
  SUBCASE("listed companion: verified and loaded")
  {
    t->trusted.sha256.emplace(extras, sha256_file_hex(extras).value_or(""));
    auto h = sealed::dlopen_verified(t->plugin, t->trusted, RTLD_NOW);
    CHECK_MESSAGE(h.has_value(), h.error_or(""));
  }
}

TEST_CASE("sealed loader: TrustedFiles lookups")  // NOLINT
{
  sealed::TrustedFiles t;
  t.prefix = "/opt/gtopt";
  t.sha256.emplace("/opt/gtopt/lib/gtopt/plugins/libgtopt_solver_cplex.so",
                   std::string(64, 'a'));
  t.sha256.emplace("/opt/gtopt/lib/gtopt/vendor/libcplex2212.so",
                   std::string(64, 'b'));
  CHECK(t.digest_of("/opt/gtopt/lib/gtopt/plugins/../plugins/"
                    "libgtopt_solver_cplex.so")
        != nullptr);
  CHECK(t.digest_of("/opt/other/libgtopt_solver_cplex.so") == nullptr);
  CHECK(t.find_by_name("libcplex2212.so")
        == fs::path {"/opt/gtopt/lib/gtopt/vendor/libcplex2212.so"});
  CHECK(t.find_by_name("libhighs.so.1").empty());
  CHECK(t.inside_prefix("/opt/gtopt/lib/gtopt/plugins"));
  CHECK_FALSE(t.inside_prefix("/opt/gtopt/../evil"));
  CHECK_FALSE(t.inside_prefix("/opt/gtopt-evil/plugins"));
  CHECK_FALSE(t.inside_prefix("/tmp/plugins"));
}

TEST_CASE("sealed loader: $GTOPT_PLUGIN_DIR is ignored")  // NOLINT
{
  const auto base = fs::canonical(gtopt::test::unique_test_dir("sealed_env"));
  const auto prefix = base / "install";
  const auto inside = prefix / "lib" / "gtopt" / "site-plugins";
  const auto outside = base / "planted";
  fs::create_directories(inside);
  fs::create_directories(outside);
  for (const auto& d : {base, outside}) {
    fs::permissions(d, fs::perms(0755));
  }
  sealed::TrustedFiles t;
  t.prefix = prefix;
  const auto exe_dir = prefix / "bin";
  const auto pinned = pinned_plugin_directory(exe_dir);

  SUBCASE("outside the install")
  {
    const auto dirs = sealed::plugin_search_dirs(outside.string(), exe_dir, &t);
    CHECK(std::ranges::find(dirs, outside) == dirs.end());
    CHECK(std::ranges::find(dirs, pinned) != dirs.end());
  }
  SUBCASE("no trusted manifest: ignored whatever it names")
  {
    const auto dirs =
        sealed::plugin_search_dirs(inside.string(), exe_dir, nullptr);
    CHECK(std::ranges::find(dirs, inside) == dirs.end());
  }
  SUBCASE("inside the install: searched (files still verified)")
  {
    const auto dirs = sealed::plugin_search_dirs(inside.string(), exe_dir, &t);
    CHECK(std::ranges::find(dirs, inside) != dirs.end());
  }
  SUBCASE("a planted plugin outside the install is never loaded")
  {
    auto inst = SealedTestInstall::make("sealed_env_plant");
    if (!inst) {
      return;
    }
    const auto planted = outside / "libgtopt_solver_planted.so";
    fs::copy_file(inst->plugin, planted);
    fs::permissions(planted, fs::perms(0644));
    // The registry is constructed (plugins discovered) before sealed
    // mode is forced, so later tests keep the normal plugin set.
    auto& reg = SolverRegistry::instance();
    const SealedLoaderGuard guard {inst->trusted};
    const auto before = reg.load_errors().size();
    CHECK_FALSE(reg.load_plugin(planted));
    REQUIRE(reg.load_errors().size() > before);
    CHECK(
        sealed_test_contains(reg.load_errors().back(), sealed::refusal_marker));
    CHECK(sealed_test_contains(reg.load_errors().back(), "not listed"));
    // Refused as unlisted before any other check opened the file: no
    // build-id identity finding for it.
    for (auto i = before; i < reg.load_errors().size(); ++i) {
      CHECK_FALSE(sealed_test_contains(reg.load_errors()[i], "build-id"));
    }
  }
}

TEST_CASE("sealed loader: listing_problem reads no file content")  // NOLINT
{
  auto t = SealedTestInstall::make("sealed_listing");
  if (!t) {
    return;
  }
  const auto euid = ::geteuid();
  CHECK(sealed::listing_problem(t->plugin, t->trusted, euid).empty());

  SUBCASE("an unlisted file")
  {
    const auto other = t->plugin.parent_path() / "libgtopt_solver_other.so";
    sealed_test_write(other, "not an ELF file\n");
    fs::permissions(other, fs::perms(0644));
    CHECK(sealed_test_contains(sealed::listing_problem(other, t->trusted, euid),
                               "not listed"));
  }
  SUBCASE("a listed file with a wrong digest passes (hash checked later)")
  {
    t->trusted.sha256[t->plugin] = std::string(64, '0');
    CHECK(sealed::listing_problem(t->plugin, t->trusted, euid).empty());
  }
  SUBCASE("a listed file on an insecure path")
  {
    fs::permissions(t->plugin, fs::perms(0666));
    CHECK_FALSE(sealed::listing_problem(t->plugin, t->trusted, euid).empty());
  }
  SUBCASE("the running install: the forced trusted list")
  {
    const auto other = t->plugin.parent_path() / "libgtopt_solver_more.so";
    sealed_test_write(other, "not an ELF file\n");
    fs::permissions(other, fs::perms(0644));
    const SealedLoaderGuard guard {t->trusted};
    CHECK(sealed::running_listing_problem(t->plugin).empty());
    CHECK(sealed_test_contains(sealed::running_listing_problem(other),
                               "not listed"));
  }
}

TEST_CASE("sealed loader: the registry uses the verified path")  // NOLINT
{
  auto t = SealedTestInstall::make("sealed_registry");
  if (!t) {
    return;
  }
  auto& reg = SolverRegistry::instance();

  SUBCASE("no trusted manifest: every plugin is refused")
  {
    sealed::set_active_for_testing(/*on=*/true);
    // The test binary runs from a build tree: no install manifest.
    const auto before = reg.load_errors().size();
    CHECK_FALSE(reg.load_plugin(t->plugin));
    sealed::set_active_for_testing(/*on=*/false);
    REQUIRE(reg.load_errors().size() > before);
    CHECK(
        sealed_test_contains(reg.load_errors().back(), sealed::refusal_marker));
  }

  SUBCASE("a verified file passes verification, then fails as no plugin")
  {
    // zlib is listed, so the sealed listing check lets it through; it
    // is no gtopt plugin (no build-id manifest, no plugin symbols), so
    // the registry rejects it afterwards -- not with a sealed refusal.
    const SealedLoaderGuard guard {t->trusted};
    const auto before = reg.load_errors().size();
    CHECK_FALSE(reg.load_plugin(t->plugin));
    REQUIRE(reg.load_errors().size() > before);
    CHECK_FALSE(
        sealed_test_contains(reg.load_errors().back(), sealed::refusal_marker));
  }
}

TEST_CASE("sealed loader: non-sealed mode is unchanged")  // NOLINT
{
  sealed::set_active_for_testing(/*on=*/false);
  if (sealed::built_sealed()) {
    MESSAGE("sealed test binary: nothing to compare");
    return;
  }
  CHECK_FALSE(sealed::active());
  auto& reg = SolverRegistry::instance();
  const auto before = reg.load_errors().size();
  // A missing file fails in dlopen as before, with no sealed refusal.
  CHECK_FALSE(reg.load_plugin("/nonexistent/libgtopt_solver_none.so"));
  REQUIRE(reg.load_errors().size() > before);
  CHECK_FALSE(
      sealed_test_contains(reg.load_errors().back(), sealed::refusal_marker));
  // An unlisted copy loads by path when not sealed (no manifest needed).
  auto t = SealedTestInstall::make("sealed_off");
  if (!t) {
    return;
  }
  void* h = ::dlopen(t->plugin.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(h != nullptr);
}

TEST_CASE("sealed loader: load_trusted_files from a manifest")  // NOLINT
{
  // The committed unsigned install vector (certification fixtures).
  const fs::path manifest = fs::path {GTOPT_TEST_FIXTURES_DIR} / "certification"
      / "vectors" / "install_unsigned" / "share" / "gtopt"
      / "install-manifest.json";
  if (!fs::exists(manifest)) {
    MESSAGE("fixture missing: " << manifest.string());
    return;
  }
  const auto trust = gtopt::test::unique_test_dir("sealed_trust");
  auto files =
      sealed::load_trusted_files(manifest, trust, /*require_signature=*/false);
  REQUIRE_MESSAGE(files.has_value(), files.error_or(""));
  CHECK_FALSE(files->sha256.empty());
  CHECK(files->signature == "unsigned");
  for (const auto& [path, digest] : files->sha256) {
    CHECK(path.is_absolute());
    CHECK(files->inside_prefix(path));
    CHECK(digest.size() == 64);
  }
  // Requiring a signature refuses an unsigned manifest.
  auto required =
      sealed::load_trusted_files(manifest, trust, /*require_signature=*/true);
  REQUIRE_FALSE(required.has_value());
  CHECK(sealed_test_contains(required.error(), "signature"));
}

TEST_CASE(  // NOLINT
    "T-H11 sealed loader: a signature is required by default [regression]")
{
  // #1214 H11: an unsigned install manifest only warned unless
  // GTOPT_SEALED_REQUIRE_SIGNATURE=1; a sealed install now requires a
  // verified signature unless the variable explicitly opts out.
  SUBCASE("the variable: unset, empty or unparsable = required")
  {
    CHECK(sealed::require_signature_for(nullptr));
    CHECK(sealed::require_signature_for(""));
    CHECK(sealed::require_signature_for("1"));
    CHECK(sealed::require_signature_for("true"));
    CHECK(sealed::require_signature_for("YES"));
    CHECK(sealed::require_signature_for("maybe"));  // fails closed
    CHECK_FALSE(sealed::require_signature_for("0"));
    CHECK_FALSE(sealed::require_signature_for("false"));
    CHECK_FALSE(sealed::require_signature_for("Off"));
    CHECK_FALSE(sealed::require_signature_for("no"));
  }

  const fs::path manifest = fs::path {GTOPT_TEST_FIXTURES_DIR} / "certification"
      / "vectors" / "install_unsigned" / "share" / "gtopt"
      / "install-manifest.json";
  if (!fs::exists(manifest)) {
    MESSAGE("fixture missing: " << manifest.string());
    return;
  }
  const auto trust = gtopt::test::unique_test_dir("sealed_trust_h11");

  SUBCASE("default: an unsigned manifest is refused, naming the opt-out")
  {
    auto files = sealed::load_trusted_files(
        manifest, trust, sealed::require_signature_for(nullptr));
    REQUIRE_FALSE(files.has_value());
    // What is missing (a signature verified by a trusted key) ...
    CHECK(sealed_test_contains(files.error(), "signature unsigned"));
    CHECK(sealed_test_contains(files.error(), "requires one verified"));
    CHECK(sealed_test_contains(files.error(), ".minisig"));
    CHECK(sealed_test_contains(files.error(), trust.string()));
    // ... and the explicit opt-out.
    CHECK(sealed_test_contains(files.error(),
                               "GTOPT_SEALED_REQUIRE_SIGNATURE=0"));
  }
  SUBCASE("opt-out (=0): accepted with a warning")
  {
    const gtopt::test::LogCapture logs;
    auto files = sealed::load_trusted_files(
        manifest, trust, sealed::require_signature_for("0"));
    REQUIRE_MESSAGE(files.has_value(), files.error_or(""));
    CHECK(files->signature == "unsigned");
    CHECK_FALSE(files->sha256.empty());
    CHECK(logs.contains("GTOPT_SEALED_REQUIRE_SIGNATURE=0"));
    CHECK(logs.contains("signature unsigned"));
  }
}

TEST_CASE(  // NOLINT
    "T-H11 vendor library: $LIBMILP_PATH follows the plugin dependency "
    "checks [regression]")
{
  // #1214 H11: the MindOpt plugin let its SDK dlopen libmindoptmilp.so
  // from any $LIBMILP_PATH, unchecked, whatever the trust mode.
  auto t = SealedTestInstall::make("vendor_lib", "libmindoptmilp.so");
  if (!t) {
    return;
  }
  const auto sdk_dir = t->plugin.parent_path();
  const auto other = fs::canonical(gtopt::test::unique_test_dir("vendor_out"));
  fs::copy_file(t->plugin, other / "libmindoptmilp.so");
  constexpr std::string_view env = "LIBMILP_PATH";
  constexpr std::string_view lib = "libmindoptmilp.so";
  const auto euid = static_cast<unsigned>(::geteuid());

  SUBCASE("standard trust: unchanged (the variable, else the SDK dir)")
  {
    const plugin_load::VendorLibraryTrust trust {
        .strict = false, .sealed = false, .trusted = nullptr, .euid = euid};
    auto d = plugin_load::vendor_library_dir(
        env, other.string(), sdk_dir, lib, trust);
    REQUIRE(d.has_value());
    CHECK(*d == other);
    d = plugin_load::vendor_library_dir(env, "", sdk_dir, lib, trust);
    REQUIRE(d.has_value());
    CHECK(*d == sdk_dir);
  }
  SUBCASE("strict: outside the trusted location is refused")
  {
    const plugin_load::VendorLibraryTrust trust {
        .strict = true, .sealed = false, .trusted = nullptr, .euid = euid};
    auto d = plugin_load::vendor_library_dir(
        env, other.string(), sdk_dir, lib, trust);
    REQUIRE_FALSE(d.has_value());
    CHECK(sealed_test_contains(d.error(), "plugin trust 'strict'"));
    CHECK(sealed_test_contains(d.error(), "$LIBMILP_PATH="));
    CHECK(sealed_test_contains(d.error(), "outside the trusted location"));
    // Unset, or naming the SDK dir itself: accepted.
    d = plugin_load::vendor_library_dir(env, "", sdk_dir, lib, trust);
    REQUIRE_MESSAGE(d.has_value(), d.error_or(""));
    CHECK(*d == sdk_dir);
    d = plugin_load::vendor_library_dir(
        env, sdk_dir.string() + "/", sdk_dir, lib, trust);
    REQUIRE_MESSAGE(d.has_value(), d.error_or(""));
    // The SDK dir unknown: refused, not unchecked.
    CHECK_FALSE(
        plugin_load::vendor_library_dir(env, "", fs::path {}, lib, trust)
            .has_value());
  }
  SUBCASE("strict: a group-writable library in the SDK dir is refused")
  {
    fs::permissions(t->plugin, fs::perms(0664));
    const plugin_load::VendorLibraryTrust trust {
        .strict = true, .sealed = false, .trusted = nullptr, .euid = euid};
    auto d = plugin_load::vendor_library_dir(env, "", sdk_dir, lib, trust);
    REQUIRE_FALSE(d.has_value());
    CHECK(sealed_test_contains(d.error(), "writable"));
  }
  SUBCASE("sealed: listed in the manifest, nowhere else")
  {
    plugin_load::VendorLibraryTrust trust {
        .strict = false, .sealed = true, .trusted = &t->trusted, .euid = euid};
    auto d = plugin_load::vendor_library_dir(env, "", sdk_dir, lib, trust);
    REQUIRE_MESSAGE(d.has_value(), d.error_or(""));
    CHECK(*d == sdk_dir);
    d = plugin_load::vendor_library_dir(
        env, other.string(), sdk_dir, lib, trust);
    REQUIRE_FALSE(d.has_value());
    CHECK(sealed_test_contains(d.error(), "sealed gtopt"));
    // Not listed in the manifest.
    auto unlisted = t->trusted;
    unlisted.sha256.clear();
    trust.trusted = &unlisted;
    d = plugin_load::vendor_library_dir(env, "", sdk_dir, lib, trust);
    REQUIRE_FALSE(d.has_value());
    CHECK(sealed_test_contains(d.error(), "not listed"));
    // No trusted manifest at all.
    trust.trusted = nullptr;
    CHECK_FALSE(plugin_load::vendor_library_dir(env, "", sdk_dir, lib, trust)
                    .has_value());
  }
}
