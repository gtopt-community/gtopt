// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_nlp_registry.cpp
 * @brief     NLP plugin validation probe: plugin exceptions stay inside
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <new>
#include <stdexcept>
#include <string>

#include <dlfcn.h>
#include <doctest/doctest.h>
#include <gtopt/nlp_registry.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <zstd.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

NlpBackend* create_throws(const char* /*name*/)
{
  throw std::runtime_error("bad option 'tol'");
}

NlpBackend* create_throws_int(const char* /*name*/)
{
  throw 42;  // NOLINT(bugprone-std-exception-baseclass,hicpp-exception-baseclass)
}

NlpBackend* create_bad_alloc(const char* /*name*/)
{
  throw std::bad_alloc {};
}

NlpBackend* create_null(const char* /*name*/)
{
  return nullptr;
}

}  // namespace

TEST_CASE("probe_nlp_backend contains plugin exceptions")  // NOLINT
{
  // A third-party plugin used to throw straight out of
  // NlpRegistry::available() / has(), leaving the plugin neither probed
  // nor failed.  Now any exception is a failed probe with a diagnostic.
  const auto r1 = probe_nlp_backend(&create_throws, "ipopt");
  CHECK_FALSE(r1.ok);
  CHECK(r1.why.contains("bad option 'tol'"));

  const auto r2 = probe_nlp_backend(&create_throws_int, "ipopt");
  CHECK_FALSE(r2.ok);
  CHECK(r2.why.contains("non-standard exception"));

  const auto r3 = probe_nlp_backend(&create_bad_alloc, "ipopt");
  CHECK_FALSE(r3.ok);
  CHECK(r3.why.contains("threw"));

  const auto r4 = probe_nlp_backend(&create_null, "ipopt");
  CHECK_FALSE(r4.ok);
  CHECK(r4.why == "no backend created");
}

TEST_CASE("NlpRegistry never dlcloses a refused plugin")  // NOLINT
{
  // A refused plugin used to be dlclose()d (the UCX libucm hook crash
  // pattern): now it stays mapped.  The fake plugin is a copy of a real
  // shared library (libzstd) without the gtopt_nlp_* entry points, with
  // a matching build-id manifest so that only the entry points refuse it.
  const auto zstd = find_loaded_object(
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
      reinterpret_cast<const void*>(&::ZSTD_versionNumber));
  if (!zstd || zstd->is_main_program || zstd->path.empty()) {
    MESSAGE("libzstd is not a shared library here: skipped");
    return;
  }
  const auto dir = gtopt::test::unique_test_dir("nlp_refused");
  const auto plugin = dir / "libgtopt_nlp_refusedfake.so";
  std::filesystem::copy_file(zstd->path, plugin);
  // ELF build-id, or the Mach-O LC_UUID on macOS (as the build writes it).
  const auto id = read_file_build_id(plugin).value_or(std::string {});
  if (!id.empty()) {
    auto sidecar = plugin;
    sidecar += k_build_id_manifest_suffix;
    std::ofstream(sidecar) << std::format(
        "{}  {}\n", id, plugin.filename().string());
  }

  auto& reg = NlpRegistry::instance();
  reg.discover_plugins(dir);
  const auto names = reg.available();  // loads (and refuses) it
  CHECK_FALSE(std::ranges::contains(names, std::string {"refusedfake"}));
  const auto errors = reg.load_errors();
  CHECK(std::ranges::any_of(errors,
                            [&](const std::string& e)
                            {
                              return e.contains(plugin.filename().string())
                                  && e.contains(
                                      "missing gtopt_nlp_* entry points");
                            }));
  // still mapped: RTLD_NOLOAD finds it without loading it again
  const auto loaded = std::filesystem::weakly_canonical(plugin);
  void* h = ::dlopen(loaded.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD);
  CHECK(h != nullptr);
  if (h != nullptr) {
    ::dlclose(h);  // only the reference RTLD_NOLOAD took
  }
}
