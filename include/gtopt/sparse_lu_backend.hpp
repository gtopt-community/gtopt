/**
 * @file      sparse_lu_backend.hpp
 * @brief     Backend function table of the sparse LU layer
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every backend (builtin, Eigen compiled in, KLU / SuperLU plugins)
 * fills one `Symbolic::Ops`.  A plugin `libgtopt_sparse_lu_<name>.so`
 * exports `extern "C" const gtopt::sparse_lu::Symbolic::Ops*
 * gtopt_sparse_lu_backend_v1()`.  Plugins are built in this tree with
 * this header, so the table may use the layer's C++ types; `abi` guards
 * against a stale plugin.
 *
 * Contract for implementers: no global or static mutable state; the
 * symbolic object is never written after `analyze` (it is shared
 * read-only across threads); everything a factor / solve writes lives
 * in the numeric object; the entry points never throw.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

#include <gtopt/sparse_lu.hpp>

namespace gtopt::sparse_lu
{

/// 2: `Ops::solve_transpose` appended (a v1 plugin's shorter table is
/// refused by the registry instead of read past its end).
inline constexpr std::uint32_t k_backend_abi = 2;
inline constexpr const char* k_plugin_entry = "gtopt_sparse_lu_backend_v1";

/// Every entry point takes the arguments of the table, whether the
/// backend needs them or not: an implementation leaves the ones it
/// ignores unnamed (`/*opts*/`) with a comment saying why.  `index`
/// receives a pivot position (LU row = column of the static order).
struct Symbolic::Ops
{
  std::uint32_t abi {k_backend_abi};
  Backend backend {Backend::builtin};
  const char* license {""};
  const char* (*version)() noexcept {nullptr};
  Status (*analyze)(const Pattern& pattern,
                    const Options& opts,
                    void** symbolic,
                    Index* index) noexcept {nullptr};
  void (*free_symbolic)(void* symbolic) noexcept {nullptr};
  std::size_t (*symbolic_bytes)(const void* symbolic) noexcept {nullptr};
  /// Allocate the numeric object and every workspace (no factor yet).
  Status (*create)(const Pattern& pattern,
                   const Options& opts,
                   const void* symbolic,
                   void** numeric) noexcept {nullptr};
  Status (*factor)(const void* symbolic,
                   void* numeric,
                   const double* values,
                   Index* index) noexcept {nullptr};
  Status (*refactor)(const void* symbolic,
                     void* numeric,
                     const double* values,
                     Index* index) noexcept {nullptr};
  Status (*solve)(const void* symbolic, void* numeric, double* rhs) noexcept {
      nullptr};
  void (*free_numeric)(void* numeric) noexcept {nullptr};
  std::size_t (*numeric_bytes)(const void* numeric) noexcept {nullptr};
  std::size_t (*fill_nnz)(const void* numeric) noexcept {nullptr};
  /// Solve A^T x = rhs in place on the factors of the last factor /
  /// refactor (no new factor; the permutations applied in reverse).
  /// nullptr: the backend has none (`Numeric::solve_transpose` returns
  /// `unavailable`).
  Status (*solve_transpose)(const void* symbolic,
                            void* numeric,
                            double* rhs) noexcept {nullptr};
};

using PluginEntry = const Symbolic::Ops* (*)();

namespace detail
{
/// The builtin backend's symbolic structure (sparse_lu.cpp).  Index
/// domains: a_ptr / l_ptr / u_ptr are indexed by LU row (n + 1 offsets);
/// a_col / l_col / u_col hold LU columns; a_pos holds the CSC slot of
/// each A entry.
struct BuiltinRows
{
  /// CSR view of A: row i = a_col / a_pos [a_ptr[i], a_ptr[i+1])
  IndexVector<Index> a_ptr, a_col, a_pos;
  /// row patterns of L (strictly lower) and U (strictly upper), sorted
  IndexVector<Index> l_ptr, l_col, u_ptr, u_col;
};
/// The builtin analysis of a valid pattern into `s`.  `fill_limit`
/// bounds nnz(L) and nnz(U) (INT32_MAX in `analyze`, where the offsets
/// must stay an Index; smaller in the tests, to reach the overflow path
/// without 2^31 entries).  ok; singular / out_of_memory with `index` the
/// row; failed on any other exception.  `block_starts` (validated by
/// the caller: increasing, disjoint pairs (k, k+1) inside [0, n)): row i
/// that reaches k or k+1 of a pair before i reaches both, so a 2x2
/// block pivot finds its multipliers' slots (`Options::
/// block_pivot_starts`); empty: the scalar structure of before.
[[nodiscard]] Status builtin_rows(
    const Pattern& p,
    Index fill_limit,
    BuiltinRows& s,
    Index& index,
    std::span<const Index> block_starts = {}) noexcept;
/// The builtin backend's table (sparse_lu.cpp).
[[nodiscard]] const Symbolic::Ops* builtin_ops() noexcept;
/// Eigen's table, or nullptr when built without Eigen.
[[nodiscard]] const Symbolic::Ops* eigen_ops() noexcept;
[[nodiscard]] const char* eigen_version() noexcept;
/// The directory of the executable that `self` links to ("" when it is
/// unreadable); an empty `self` (outside the tests) is the running
/// executable (`platform::executable_path()`: /proc/self/exe on Linux).
[[nodiscard]] std::filesystem::path exe_dir(
    const std::filesystem::path& self = {});
/// The sparse-LU plugin search path of the running process: the sealed
/// install's directory in sealed mode, else the closed-by-default path
/// shared with the LP solver and NLP registries
/// (`closed_plugin_search_dirs`): an external `$GTOPT_PLUGIN_DIR` only
/// with `$GTOPT_ALLOW_EXTERNAL_PLUGINS`.  Read once by the registry.
[[nodiscard]] std::vector<std::filesystem::path> plugin_search_dirs();
}  // namespace detail

}  // namespace gtopt::sparse_lu
