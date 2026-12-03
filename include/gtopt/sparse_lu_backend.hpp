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

#include <gtopt/sparse_lu.hpp>

namespace gtopt::sparse_lu
{

inline constexpr std::uint32_t k_backend_abi = 1;
inline constexpr const char* k_plugin_entry = "gtopt_sparse_lu_backend_v1";

struct Symbolic::Ops
{
  std::uint32_t abi {k_backend_abi};
  Backend backend {Backend::builtin};
  const char* license {""};
  const char* (*version)() noexcept {nullptr};
  Status (*analyze)(const Pattern& pattern,
                    const Options& opts,
                    void** symbolic,
                    int* index) noexcept {nullptr};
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
                   int* index) noexcept {nullptr};
  Status (*refactor)(const void* symbolic,
                     void* numeric,
                     const double* values,
                     int* index) noexcept {nullptr};
  Status (*solve)(const void* symbolic, void* numeric, double* rhs) noexcept {
      nullptr};
  void (*free_numeric)(void* numeric) noexcept {nullptr};
  std::size_t (*numeric_bytes)(const void* numeric) noexcept {nullptr};
  std::size_t (*fill_nnz)(const void* numeric) noexcept {nullptr};
};

using PluginEntry = const Symbolic::Ops* (*)();

namespace detail
{
/// The builtin backend's table (sparse_lu.cpp).
[[nodiscard]] const Symbolic::Ops* builtin_ops() noexcept;
/// Eigen's table, or nullptr when built without Eigen.
[[nodiscard]] const Symbolic::Ops* eigen_ops() noexcept;
[[nodiscard]] const char* eigen_version() noexcept;
}  // namespace detail

}  // namespace gtopt::sparse_lu
