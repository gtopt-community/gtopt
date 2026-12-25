/**
 * @file      sparse_lu_backend.hpp
 * @brief     The sparse LU plugin ABI of gtopt (KLU / SuperLU)
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A backend is one function table, `gtlu::Symbolic::Ops`
 * (<gtlu/sparse_lu_backend.hpp>, gtopt-lu: the contract for
 * implementers is there).  A gtopt plugin `libgtopt_sparse_lu_<name>.so`
 * exports `extern "C" const gtopt::sparse_lu::Symbolic::Ops*
 * gtopt_sparse_lu_backend_v1()`; it is built in this tree against the
 * gtopt-lu headers, so the table may use the library's C++ types, and
 * `abi` (`gtlu::k_backend_abi`) guards against a stale plugin.  The host
 * loads it (source/sparse_lu.cpp) and hands the table to gtopt-lu.
 */

#pragma once

#include <filesystem>
#include <vector>

#include <gtlu/sparse_lu_backend.hpp>
#include <gtopt/sparse_lu.hpp>

namespace gtopt::sparse_lu
{

using gtlu::k_backend_abi;

inline constexpr const char* k_plugin_entry = "gtopt_sparse_lu_backend_v1";

using PluginEntry = const Symbolic::Ops* (*)();

namespace plugin_detail
{
/// The directory of the executable that `self` links to ("" when it is
/// unreadable); an empty `self` (outside the tests) is the running
/// executable (`platform::executable_path()`: /proc/self/exe on Linux).
[[nodiscard]] std::filesystem::path exe_dir(
    const std::filesystem::path& self = {});
/// The sparse-LU plugin search path of the running process: the sealed
/// install's directory in sealed mode, else the closed-by-default path
/// shared with the LP solver and NLP registries
/// (`closed_plugin_search_dirs`): an external `$GTOPT_PLUGIN_DIR` only
/// with `$GTOPT_ALLOW_EXTERNAL_PLUGINS`.  Read once per plugin probe.
[[nodiscard]] std::vector<std::filesystem::path> plugin_search_dirs();
/// The probe gtopt installs into gtopt-lu: find, check and open
/// `libgtopt_sparse_lu_<name>.so` for `klu` / `superlu`.
[[nodiscard]] gtlu::ExternalBackend probe_plugin(Backend b);
}  // namespace plugin_detail

}  // namespace gtopt::sparse_lu
