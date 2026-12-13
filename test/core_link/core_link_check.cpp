// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      core_link_check.cpp
 * @brief     Links ONLY gtopt::gtopt_core and uses every core piece
 *
 * ctest `gtopt_core.link_check`: a core file that calls into libgtopt
 * leaves an undefined symbol here, so the build fails.  This is the
 * contract gtopt-stability relies on.
 */

#include <array>
#include <atomic>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <tuple>

#include <gtopt/ac_network.hpp>
#include <gtopt/ac_power_flow.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/install_manifest.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/merge_by_uid.hpp>
#include <gtopt/output_hash_registry.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/plugin_loader.hpp>
#include <gtopt/resource_pool.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/staged_output.hpp>
#include <gtopt/validation/check_runner.hpp>

namespace
{
int run_all()
{
  using namespace gtopt;
  int failures = 0;
  const auto fail = [&](const char* what)
  {
    std::fprintf(stderr, "core link check: %s\n", what);  // NOLINT
    ++failures;
  };

  CaseMerger merger;
  if (!merger.add_text(R"({"bus_array":[{"uid":1,"name":"b1"}]})", "a.json")
      || !merger.add_text(R"({"bus_array":[{"uid":2,"name":"b2"}]})", "b.json")
      || !merger.ok())
  {
    fail("merge_by_uid");
  }
  if (merger.merged_text()
      != R"({"bus_array":[{"name":"b1","uid":1},)"
         R"({"name":"b2","uid":2}]})")
  {
    fail("merged text");
  }

  if (!jcs::parse("[1.0,true,null]")) {
    fail("jcs::parse");
  }

  (void)plugin_check_policy();
  (void)insecure_plugin_location("/nonexistent/libgtopt_x.so");

  ResourcePool<int> pool {[] { return std::make_unique<int>(7); },
                          {.keep_warm = 1}};
  if (pool.with([](int& v) { return v; }) != 7) {
    fail("ResourcePool");
  }

  if (sparse_lu::available_backends().empty()) {
    fail("sparse_lu");
  }
  (void)acpf::validate(acpf::Network {});
  std::ignore = install_manifest::parse("");
  if (build_info().version_string().empty()) {
    fail("build_info");
  }

  // phase 2: the network rows / fingerprint (their SystemLP entry
  // points are referenced, so ac_network.o and its closure link), the
  // validation framework, the writers
  const std::array<std::atomic<const void*>, 2> refs {
      reinterpret_cast<const void*>(&acpf::network_rows),  // NOLINT
      reinterpret_cast<const void*>(&acpf::network_fingerprint),  // NOLINT
  };
  if (refs[0].load() == nullptr || refs[1].load() == nullptr) {
    fail("ac_network");
  }
  if (acpf::canonical_row(acpf::dc_row(Uid {1}, Uid {1}, Uid {2})).empty()) {
    fail("network row");
  }
  {
    ValidationExecutor exec {1, /*parallel_allowed=*/false};
    int seen = 0;
    exec.for_each_index(3, [&](std::size_t) { ++seen; });
    if (seen != 3) {
      fail("ValidationExecutor");
    }
  }
  if (output_seal_hook() != nullptr) {
    fail("no confidential-mode hook in a core-only binary");
  }
  (void)output_cert::OutputHashRegistry::instance().active();
  (void)output_write_failure_count();
  if (!CsvTable({{.name = "a"}}).to_csv()) {
    fail("CsvTable");
  }
  (void)fio::fsync_policy();
  if (staging_path_of("d/f.parquet") != "d/.f.parquet.tmp") {
    fail("staging_path_of");
  }
  return failures == 0 ? 0 : 1;
}
}  // namespace

int main()
{
  try {
    return run_all();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "core link check: %s\n", e.what());  // NOLINT
  } catch (...) {
    std::fprintf(stderr, "core link check: unknown exception\n");  // NOLINT
  }
  return 1;
}
