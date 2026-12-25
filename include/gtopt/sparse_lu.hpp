/**
 * @file      sparse_lu.hpp
 * @brief     gtopt's sparse LU: gtopt-lu (gtlu) plus the plugin backends
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The sparse LU is the library gtopt-lu (namespace `gtlu`, MIT OR
 * Apache-2.0, <gtlu/sparse_lu.hpp>): patterns, `analyze` -> `Symbolic`,
 * per-thread `Numeric` (factor / refactor / solve / solve_transpose,
 * refinement, condest), the builtin backend and, compiled in on request
 * (`-DGTOPT_SPARSE_LU_EIGEN=ON`), Eigen.  Every type and function is
 * documented there; this header gives them their gtopt names
 * (`gtopt::sparse_lu::X` is `gtlu::X`).
 *
 * What stays in gtopt is the KLU (LGPL) and SuperLU backends, built as
 * dlopen'd plugins (`libgtopt_sparse_lu_<name>.so`, opt-in with
 * `-DGTOPT_SPARSE_LU_KLU` / `_SUPERLU`) and loaded after the same
 * closed-by-default / sealed / integrity checks as the LP solver plugins
 * (source/sparse_lu.cpp).  gtopt hands them to gtopt-lu through
 * `gtlu::set_external_backend_probe`; the registry readers below
 * (`analyze`, `SymbolicCache`, `available_backends`, `is_available`,
 * `backend_info`) install that probe first, so a gtopt caller sees the
 * plugins without any set-up call.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <gtlu/sparse_lu.hpp>
#include <gtopt/index_vector.hpp>
#include <gtopt/strict_index.hpp>

namespace gtopt::sparse_lu
{

// ---- the gtopt-lu API under its gtopt names ----

namespace detail = gtlu::detail;

using gtlu::backend_name;
using gtlu::backward_error;
using gtlu::choose_auto;
using gtlu::multiply;
using gtlu::ordering_name;
using gtlu::parse_backend;
using gtlu::parse_ordering;
using gtlu::parse_pivot_mode;
using gtlu::parse_pivoting;
using gtlu::parse_scaling;
using gtlu::pivot_mode_name;
using gtlu::pivoting_name;
using gtlu::scaling_name;

using gtlu::Backend;
using gtlu::BackendInfo;
using gtlu::CscSlot;
using gtlu::CscSlotTag;
using gtlu::EntryOrd;
using gtlu::EntryOrdTag;
using gtlu::Error;
using gtlu::Expected;
using gtlu::LuCol;
using gtlu::LuColTag;
using gtlu::LuRow;
using gtlu::LuRowTag;
using gtlu::Numeric;
using gtlu::NumericStats;
using gtlu::Options;
using gtlu::Ordering;
using gtlu::Pattern;
using gtlu::PatternBuilder;
using gtlu::Pivoting;
using gtlu::PivotMode;
using gtlu::RawIdx;
using gtlu::RawPatternBuilder;
using gtlu::Scaling;
using gtlu::Status;
using gtlu::Symbolic;
using gtlu::SymbolicPtr;

/// The gtopt-lu version this gtopt was built with ("0.1.0").
[[nodiscard]] inline std::string_view lu_version() noexcept
{
  return gtlu::version();
}

// ---- the registry readers, with gtopt's plugin backends ----

/// Install gtopt's KLU / SuperLU plugin probe into gtopt-lu (once per
/// process; thread-safe; the plugins themselves are searched and opened
/// at their first lookup).  The readers below call it; a caller that
/// uses `gtlu::` directly calls it first.
void install_plugin_backends() noexcept;

/// `gtlu::analyze` with the plugin backends available.
[[nodiscard]] Expected<SymbolicPtr> analyze(Backend backend,
                                            Pattern pattern,
                                            const Options& opts = {});

/// `gtlu::SymbolicCache` with the plugin backends available.  It holds
/// the gtopt-lu cache instead of deriving from it: `gtlu::SymbolicCache::
/// get` is not virtual, so a derived cache reached through a
/// `gtlu::SymbolicCache&` would skip the plugin probe.  Not convertible
/// to the gtopt-lu type: every lookup goes through `get` below.
class SymbolicCache
{
public:
  explicit SymbolicCache(std::size_t capacity = 64)
      : m_cache_(capacity)
  {
  }

  [[nodiscard]] Expected<SymbolicPtr> get(Backend backend,
                                          const Pattern& pattern,
                                          const Options& opts = {})
  {
    install_plugin_backends();
    return m_cache_.get(backend, pattern, opts);
  }
  [[nodiscard]] std::size_t size() const { return m_cache_.size(); }
  [[nodiscard]] std::int32_t hits() const { return m_cache_.hits(); }

private:
  gtlu::SymbolicCache m_cache_;
};

/// Every backend, available or not, the plugins probed.
[[nodiscard]] std::vector<BackendInfo> available_backends();
[[nodiscard]] bool is_available(Backend b);
[[nodiscard]] BackendInfo backend_info(Backend b);

/// Why the sparse LU plugin file @p path must not be dlopen'ed: the same
/// pre-load integrity checks as the LP / NLP plugin registries (insecure
/// location, ELF build-id vs its `.build-id` manifest under the plugin
/// check policy).  Empty when it may be loaded; a `warning`-mode finding
/// is logged and still allowed.
[[nodiscard]] std::string plugin_preload_refusal(
    const std::filesystem::path& path);

}  // namespace gtopt::sparse_lu
