// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fake_commercial_solver_plugin.cpp
 * @brief     A fake commercial solver plugin that records being opened
 *            and asked for a backend (test_gtopt_cli.cpp, internal #1120)
 *
 * Built by test/CMakeLists.txt as
 * `fake_commercial_plugins/libgtopt_solver_cplex.so`.  Loading it (its
 * static initialiser: where a vendor library would start an environment
 * or a licence check) appends "open" to the file named by
 * `$GTOPT_TEST_FAKE_PLUGIN_MARKER`; `gtopt_create_backend` (the solver
 * environment) appends "env".  `gtopt --version` must leave the file
 * absent.  No gtopt code; plain C++ I/O only.
 */

#include <cstdlib>
#include <fstream>

namespace
{

void fake_plugin_mark(const char* what) noexcept
{
  const char* path = std::getenv("GTOPT_TEST_FAKE_PLUGIN_MARKER");
  if (path == nullptr || *path == '\0') {
    return;
  }
  try {
    std::ofstream out {path, std::ios::app};
    out << what << '\n';
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // A test helper: a failed write shows up as a missing marker.
  }
}

const bool k_fake_plugin_opened = [] noexcept
{
  fake_plugin_mark("open");
  return true;
}();

}  // namespace

extern "C"
{
int gtopt_plugin_abi_version()  // NOLINT
{
  return k_fake_plugin_opened ? -1 : -2;  // never a valid ABI
}

const char* gtopt_plugin_name()  // NOLINT
{
  return "cplex";
}

void* gtopt_create_backend(const char* /*solver_name*/)  // NOLINT
{
  fake_plugin_mark("env");
  return nullptr;
}
}
