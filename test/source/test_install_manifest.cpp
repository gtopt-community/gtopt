// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/install_manifest.hpp>
#include <gtopt/sha256.hpp>
#include <sys/stat.h>
#include <unistd.h>

#include "minisign_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace fs = std::filesystem;

void im_write(const fs::path& p, std::string_view text)
{
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << text;
}

[[nodiscard]] std::string im_read(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return std::move(ss).str();
}

/// A temporary install layout: bin/gtopt, one plugin, and the manifest.
struct ImLayout
{
  fs::path prefix;
  fs::path manifest;
  fs::path exe;
  fs::path plugin;
};

[[nodiscard]] std::string im_manifest_text(
    const ImLayout& l,
    std::string_view binary = "bin/gtopt",
    std::string_view format_version = "1")
{
  const auto exe_sha = sha256_hex(im_read(l.exe));
  const auto plugin_sha = sha256_hex(im_read(l.plugin));
  return std::format(
      R"({{"_type": "https://in-toto.io/Statement/v1",
  "subject": [
    {{"name": "bin/gtopt", "digest": {{"sha256": "{}"}}}},
    {{"name": "lib/gtopt/plugins/libgtopt_solver_x.so",
      "digest": {{"sha256": "{}"}}}}],
  "predicateType": "https://slsa.dev/provenance/v1",
  "predicate": {{"buildDefinition": {{
    "buildType": "x#install-v1",
    "externalParameters": {{"version": "9.9.9-test"}},
    "internalParameters": {{"format": "gtopt-install-manifest",
      "format_version": {}, "prefix_relpath": "../..",
      "binary": "{}", "sums_file": "install-SHA256SUMS",
      "build_ids": {{}}}},
    "resolvedDependencies": []}},
    "runDetails": {{"builder": {{"id": "x"}},
      "metadata": {{"finishedOn": "2026-12-01T00:00:00Z"}}}}}}}})",
      exe_sha,
      plugin_sha,
      format_version,
      binary);
}

[[nodiscard]] ImLayout im_layout(std::string_view tag)
{
  const auto prefix = test::unique_test_dir(tag);
  ImLayout l {
      .prefix = prefix,
      .manifest = prefix / "share" / "gtopt" / "install-manifest.json",
      .exe = prefix / "bin" / "gtopt",
      .plugin = prefix / "lib" / "gtopt" / "plugins" / "libgtopt_solver_x.so",
  };
  im_write(l.exe, "ELF gtopt binary bytes");
  im_write(l.plugin, "ELF plugin bytes");
  im_write(l.manifest, im_manifest_text(l));
  return l;
}

[[nodiscard]] bool im_has(const std::vector<std::string>& v,
                          std::string_view needle)
{
  return std::ranges::any_of(
      v, [&](const std::string& s) { return s.contains(needle); });
}

}  // namespace

TEST_CASE("install manifest: parse rejects malformed manifests")  // NOLINT
{
  const auto l = im_layout("im_parse");
  const auto good = install_manifest::parse(im_read(l.manifest));
  REQUIRE(good.has_value());
  CHECK(good.value_or(install_manifest::Manifest {}).subjects.size() == 2);
  CHECK(good.value_or(install_manifest::Manifest {}).version == "9.9.9-test");

  CHECK_FALSE(install_manifest::parse("[]").has_value());
  CHECK_FALSE(install_manifest::parse("{").has_value());
  // Unknown format version: a newer manifest, not silently accepted.
  const auto v2 =
      install_manifest::parse(im_manifest_text(l, "bin/gtopt", "2"));
  REQUIRE_FALSE(v2.has_value());
  CHECK(v2.error().contains("not supported"));
  // A non-integer / out-of-range format_version is rejected, never cast
  // (1.5 used to truncate to a supported 1; 1e300 / -1e300 were UB).
  for (const auto* bad : {"1.5", "1e300", "-1e300", "4294967297"}) {
    CAPTURE(bad);
    const auto r =
        install_manifest::parse(im_manifest_text(l, "bin/gtopt", bad));
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("not supported"));
  }
  // The binary must be one of the subjects.
  CHECK_FALSE(
      install_manifest::parse(im_manifest_text(l, "bin/other")).has_value());
  // Unsafe subject names are rejected.
  auto text = im_manifest_text(l);
  const auto pos = text.find("bin/gtopt\", \"digest");
  REQUIRE(pos != std::string::npos);
  auto unsafe = text;
  unsafe.replace(pos, 9, "../gtopt");
  CHECK_FALSE(install_manifest::parse(unsafe).has_value());
  fs::remove_all(l.prefix);
}

TEST_CASE("install manifest: build provenance")  // NOLINT
{
  const auto l = im_layout("im_provenance");
  auto text = im_manifest_text(l);
  const std::string_view empty = R"("resolvedDependencies": [])";
  const auto pos = text.find(empty);
  REQUIRE(pos != std::string::npos);

  // No provenance (an older manifest): accepted, nothing shown.
  const auto bare = install_manifest::parse(text);
  REQUIRE(bare.has_value());
  CHECK(bare.value_or(install_manifest::Manifest {}).source_commit.empty());
  CHECK(install_manifest::verify(l.manifest, l.exe, l.prefix / "t")
            .source.empty());

  const std::string commit(40, 'a');
  auto with = text;
  with.replace(pos,
               empty.size(),
               std::format(
                   R"("resolvedDependencies": [
        {{"name": "spdlog", "uri": "pkg:generic/spdlog@1.15.0",
          "digest": {{"gitCommit": "{}"}}}},
        {{"name": "gtopt-source", "uri": "git+https://x",
          "digest": {{"sha256": "{}", "gitCommit": "{}", "gitTree": "{}"}},
          "annotations": {{"git_describe": "v1-1-gabc", "git_dirty": true,
                          "git_diff_sha256": ""}}}}])",
                   std::string(40, 'b'),
                   std::string(64, 'c'),
                   commit,
                   std::string(40, 'd')));
  const auto m = install_manifest::parse(with);
  REQUIRE(m.has_value());
  CHECK(m.value_or(install_manifest::Manifest {}).source_commit == commit);
  CHECK(m.value_or(install_manifest::Manifest {}).source_dirty);

  {
    std::ofstream out(l.manifest, std::ios::binary | std::ios::trunc);
    out << with;
  }
  const auto r = install_manifest::verify(l.manifest, l.exe, l.prefix / "t");
  CHECK(r.ok());
  CHECK(r.source == std::format("commit {} (dirty)", commit));

  // A clean source and a resolvedDependencies that is not an array.
  auto clean = with;
  clean.replace(clean.find("true"), 4, "false");
  CHECK_FALSE(install_manifest::parse(clean)
                  .value_or(install_manifest::Manifest {})
                  .source_dirty);
  auto odd = text;
  odd.replace(pos, empty.size(), R"("resolvedDependencies": {})");
  REQUIRE(install_manifest::parse(odd).has_value());
  fs::remove_all(l.prefix);
}

TEST_CASE("install manifest: verify an install layout")  // NOLINT
{
  auto l = im_layout("im_verify");
  const auto none = l.prefix / "no-trust";

  SUBCASE("intact install")
  {
    const auto r = install_manifest::verify(l.manifest, l.exe, none);
    CHECK(r.ok());
    CHECK(r.checked == 2);
    CHECK(r.signature == "unsigned");
    CHECK(r.version == "9.9.9-test");
    CHECK(fs::equivalent(r.prefix, l.prefix));
  }
  SUBCASE("tampered plugin")
  {
    im_write(l.plugin, "ELF plugin bytes, patched");
    const auto r = install_manifest::verify(l.manifest, l.exe, none);
    CHECK_FALSE(r.ok());
    CHECK(im_has(r.problems, "libgtopt_solver_x.so: SHA-256"));
  }
  SUBCASE("tampered binary")
  {
    im_write(l.exe, "another binary");
    const auto r = install_manifest::verify(l.manifest, {}, none);
    CHECK_FALSE(r.ok());
    CHECK(im_has(r.problems, "bin/gtopt: SHA-256"));
  }
  SUBCASE("missing plugin")
  {
    fs::remove(l.plugin);
    const auto r = install_manifest::verify(l.manifest, l.exe, none);
    CHECK(im_has(r.problems, "missing or unreadable"));
    CHECK(r.checked == 1);
  }
  SUBCASE("a copy of the binary elsewhere is not the installed one")
  {
    const auto copy = l.prefix / "copy" / "gtopt";
    fs::create_directories(copy.parent_path());
    fs::copy_file(l.exe, copy);
    const auto r = install_manifest::verify(l.manifest, copy, none);
    CHECK(im_has(r.problems, "is not the installed"));
  }
  SUBCASE("missing manifest")
  {
    const auto r =
        install_manifest::verify(l.prefix / "nope.json", l.exe, none);
    CHECK(im_has(r.problems, "cannot read"));
  }
  SUBCASE("release signature")
  {
    const auto key = test::ms_make_key();
    const auto trust = l.prefix / "trust";
    fs::create_directories(trust);
    ::chmod(trust.c_str(), 0755);
    im_write(trust / "release.pub", test::ms_public_key_text(key));
    ::chmod((trust / "release.pub").c_str(), 0644);
    const auto sig = l.manifest.string() + ".minisig";
    im_write(sig, test::ms_sign(im_read(l.manifest), key));

    auto r = install_manifest::verify(l.manifest, l.exe, trust);
    CHECK(r.ok());
    CHECK(r.signature.starts_with("verified "));
    // Unknown signer: logged, not a failure.
    r = install_manifest::verify(l.manifest, l.exe, none);
    CHECK(r.ok());
    CHECK(r.signature.starts_with("untrusted "));
    // A manifest edited after signing (e.g. to cover a swapped binary).
    im_write(l.exe, "swapped binary");
    im_write(l.manifest, im_manifest_text(l));
    r = install_manifest::verify(l.manifest, l.exe, trust);
    CHECK_FALSE(r.ok());
    CHECK(r.signature.starts_with("invalid: "));
    CHECK(im_has(r.problems, "release signature does not verify"));
    // A garbled signature file.
    im_write(sig, "garbage");
    r = install_manifest::verify(l.manifest, l.exe, trust);
    CHECK_FALSE(r.ok());
  }
  fs::remove_all(l.prefix);
}

TEST_CASE("install manifest: pre-run check of the running gtopt")  // NOLINT
{
  // Neither requested nor full: nothing to do.
  CHECK(install_manifest::check_running_binary(/*requested=*/false,
                                               /*full=*/false)
            .has_value());
  // The test binary lives in a build tree: no manifest next to it.
  const auto requested = install_manifest::check_running_binary(
      /*requested=*/true, /*full=*/false);
  REQUIRE_FALSE(requested.has_value());
  CHECK(requested.error().starts_with("Invalid configuration"));
  CHECK(requested.error().contains("no install manifest"));
  // Full tier in a build tree: silent, not an error.
  CHECK(
      install_manifest::check_running_binary(/*requested=*/false, /*full=*/true)
          .has_value());
}

TEST_CASE(  // NOLINT
    "release_trust_dir: sealed mode honours only a root-owned trust dir "
    "[regression]")
{
  // #1214 (H11): $GTOPT_RELEASE_TRUST_DIR redirected the
  // signature check of a SEALED install to any directory, so whoever
  // controls the environment could sign a manifest with their own key.
  namespace im = gtopt::install_manifest;
  const auto mine = gtopt::test::unique_test_dir("release_trust_user");
  const std::filesystem::path deflt {im::default_release_trust_dir};

  // Unset: the default, sealed or not.
  CHECK(im::release_trust_dir_for("", false) == deflt);
  CHECK(im::release_trust_dir_for("", true) == deflt);
  // Not sealed: the variable is honoured as before.
  CHECK(im::release_trust_dir_for(mine.string(), false) == mine);
  if (::geteuid() != 0) {
    // Sealed: a directory the (non-root) user owns is ignored.
    CHECK(im::release_trust_dir_for(mine.string(), true) == deflt);
  }
  // Sealed: a missing directory is ignored too.
  CHECK(im::release_trust_dir_for((mine / "nope").string(), true) == deflt);
  // Sealed: a root-owned directory closed to group and others is kept.
  struct stat st {};
  if (::stat("/", &st) == 0 && st.st_uid == 0
      && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0)
  {
    CHECK(im::release_trust_dir_for("/", true) == std::filesystem::path {"/"});
  }
  std::filesystem::remove_all(mine);
}
