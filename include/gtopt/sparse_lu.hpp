/**
 * @file      sparse_lu.hpp
 * @brief     Library-independent sparse LU with pluggable backends
 * @date      Sun Nov 29 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A square, non-symmetric sparse system A x = b is solved in three
 * steps that map one to one onto KLU / SuperLU / Eigen and the builtin
 * factorisation:
 *
 * - `analyze(backend, pattern)` -> `Symbolic`: the ordering, elimination
 *   structure and pivot hints of a sparsity pattern.  Immutable after
 *   construction and safe to share read-only across threads (held by
 *   `std::shared_ptr<const Symbolic>`).
 * - `Numeric(symbolic)`: the per-thread numeric factors and every
 *   workspace (rhs scratch, permutations, the library's own common
 *   block).  `factor(values)` factors with pivoting, `refactor(values)`
 *   reuses the pivot sequence of the previous `factor`; `solve(rhs)`
 *   works in place.  A `Numeric` belongs to one thread (or one pool
 *   task) at a time.
 * - values are passed in the pattern's own CSC order: callers assemble
 *   straight into that layout (see `PatternBuilder`: a value-scatter map
 *   from the assembly order to the CSC slots, built once).
 *
 * Cost model: the backend is resolved once per `Numeric` into a table
 * of function pointers (one indirect call per factor / refactor /
 * solve, nothing per nonzero); no call copies or converts the matrix;
 * after the first `factor` the builtin backend and KLU allocate
 * nothing (SuperLU's dgstrf and Eigen's factorize allocate internally:
 * reported by the bake-off).
 *
 * Thread-safety contract: no backend keeps global or static mutable
 * state.  The only process-wide object is the registry of available
 * backends, built once under `std::call_once` and read-only afterwards.
 * Optional backends, opt-in at configure time (`GTOPT_SPARSE_LU_KLU`,
 * `_SUPERLU`, `_EIGEN`, default OFF): KLU and SuperLU are dlopen'd
 * plugins (`libgtopt_sparse_lu_<name>.so`, searched like the LP solver
 * plugins); Eigen is compiled in.  A backend that is not built is
 * reported by `available_backends()` (its note names the option).
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt::sparse_lu
{

enum class Backend : std::uint8_t
{
  builtin,  ///< static-pivot up-looking LU (always present)
  klu,  ///< SuiteSparse KLU (BTF + AMD, partial pivoting), plugin
  eigen,  ///< Eigen SparseLU (COLAMD, supernodal), compiled in
  superlu,  ///< SuperLU serial (COLAMD, supernodal), plugin
};

/// "builtin", "klu", "eigen", "superlu".
[[nodiscard]] std::string_view backend_name(Backend b) noexcept;
/// Parse a backend name (case-insensitive); nullopt-like false on error.
[[nodiscard]] bool parse_backend(std::string_view name, Backend& out) noexcept;

enum class Status : std::uint8_t
{
  ok,
  singular,  ///< structurally or numerically singular (zero pivot)
  tiny_pivot,  ///< a pivot failing `Options::pivot_mode` / a NaN or Inf
               ///< pivot / growth above `Options::growth_limit` (builtin)
  invalid,  ///< bad pattern / sizes / call order
  unavailable,  ///< backend not built or its plugin not found
  out_of_memory,
  failed,  ///< any other library error
};

struct Error
{
  Status status {Status::failed};
  int index {-1};  ///< the failing pivot (column), when known
  std::string message {};
};

template<typename T = void>
using Expected = std::expected<T, Error>;

/// Square n x n sparsity pattern in compressed sparse column form:
/// `col_ptr` of size n + 1, `row_idx` sorted within each column, no
/// duplicates.  `analyze` checks all of it in O(n + nnz) before any
/// backend reads the pattern (n >= 0, col_ptr[0] == 0, col_ptr[n] ==
/// nnz, col_ptr non-decreasing, rows in [0, n) strictly increasing per
/// column) and returns `Status::invalid` for a malformed one, so an
/// untrusted pattern never aborts.
struct Pattern
{
  int n {0};
  std::vector<int> col_ptr {};
  std::vector<int> row_idx {};

  [[nodiscard]] std::size_t nnz() const noexcept { return row_idx.size(); }
  [[nodiscard]] bool operator==(const Pattern&) const = default;
};

/// Builds a `Pattern` from the (row, col) entries in the order an
/// assembly loop produces them (duplicates allowed) and the scatter map
/// `slot[k]` = CSC position of the k-th entry, so every later assembly
/// with the same sequence writes `values[slot[k]] += v_k` directly.
/// A negative n or an entry outside [0, n) x [0, n) builds no CSC: the
/// returned pattern has an empty `col_ptr` (`analyze` -> `invalid`) and
/// every slot is -1.
class PatternBuilder
{
public:
  explicit PatternBuilder(int n)
      : m_n_(n)
  {
  }
  void add(int row, int col) { m_entries_.push_back({row, col}); }
  [[nodiscard]] std::size_t size() const noexcept { return m_entries_.size(); }
  /// The pattern and the scatter map (one slot per `add`).
  [[nodiscard]] Pattern finish(std::vector<int>& slot) const;

private:
  struct Entry
  {
    int row;
    int col;
  };
  int m_n_;
  std::vector<Entry> m_entries_;
};

/// How the builtin backend judges a pivot d_k (`Options::pivot_mode`).
enum class PivotMode : std::uint8_t
{
  /// d_k fails when |d_k| <= pivot_tolerance · s_k, with
  /// s_k = max(max_j |a_kj|, max_{j>k} |u_kj|): the largest entry of row
  /// k of A and of the reduced row k of U, both read by the up-looking
  /// factorisation anyway (O(nnz + fill), no extra memory).  Invariant
  /// under row (equation) scaling, e.g. MW vs p.u. mismatches; it bounds
  /// |u_kj / d_k| <= 1 / tol, so x_k is never recovered from a
  /// cancellation of entries 1/tol times larger.  A NaN / Inf anywhere in
  /// row k of A or U also fails row k.  Not invariant under column
  /// scaling (no O(nnz) local test is).  Default.
  relative,
  /// d_k fails when |d_k| <= pivot_tolerance (absolute; the behaviour
  /// before `relative`, kept reachable).  A NaN / Inf off the pivots
  /// propagates to the solution.
  absolute,
};

/// "relative", "absolute".
[[nodiscard]] std::string_view pivot_mode_name(PivotMode m) noexcept;
/// Parse a pivot mode (case-insensitive); false on error.
[[nodiscard]] bool parse_pivot_mode(std::string_view name,
                                    PivotMode& out) noexcept;

struct Options
{
  /// Builtin: a pivot failing the `pivot_mode` test fails with
  /// `tiny_pivot` (exactly 0: `singular`); the caller then refactors with
  /// another backend or a dense LU.  Must be finite and >= 0 (`analyze`
  /// returns `invalid` otherwise); 0 fails only exact-zero and non-finite
  /// pivots.  A NaN / Inf pivot always fails (`tiny_pivot`).
  double pivot_tolerance {1e-12};
  /// Pivoting backends: partial-pivoting threshold (KLU `tol`, SuperLU
  /// `DiagPivotThresh`, 1 = classic partial pivoting).
  double pivot_threshold {0.001};
  /// Time every factor / refactor / solve (`Numeric::stats`).
  bool profile {false};
  // appended fields: a plugin built against the older layout reads the
  // prefix above unchanged
  /// Builtin: the pivot test (see `PivotMode`).
  PivotMode pivot_mode {PivotMode::relative};
  /// Builtin: element-growth check.  When max|U| > growth_limit · max|A|
  /// the factor fails with `tiny_pivot` at the row holding max|U| (the
  /// caller re-pivots or takes the dense LU): catches Wilkinson-type
  /// growth (2^{n−1}) that no single pivot test sees.  0 = off; otherwise
  /// >= 1 (`analyze` returns `invalid`).  With `relative` it costs one
  /// comparison per row (the row maxima are already there); with
  /// `absolute` it adds the |·| scan of A and U.
  double growth_limit {1e8};

  [[nodiscard]] bool operator==(const Options&) const = default;
};

/// The immutable, shareable analysis of one pattern.
class Symbolic
{
public:
  struct Ops;  ///< backend function table (sparse_lu_backend.hpp)

  Symbolic(Backend backend,
           Pattern pattern,
           const Ops* ops,
           void* handle,
           std::shared_ptr<const void> keep_alive,
           Options opts) noexcept;
  ~Symbolic();
  Symbolic(const Symbolic&) = delete;
  Symbolic& operator=(const Symbolic&) = delete;
  Symbolic(Symbolic&&) = delete;
  Symbolic& operator=(Symbolic&&) = delete;

  [[nodiscard]] Backend backend() const noexcept { return m_backend_; }
  [[nodiscard]] const Pattern& pattern() const noexcept { return m_pattern_; }
  [[nodiscard]] const Options& options() const noexcept { return m_opts_; }
  /// Bytes of the backend's symbolic object (ordering, etree, ...).
  [[nodiscard]] std::size_t memory_bytes() const noexcept;
  [[nodiscard]] const Ops* ops() const noexcept { return m_ops_; }
  [[nodiscard]] const void* handle() const noexcept { return m_handle_; }

private:
  Backend m_backend_;
  Pattern m_pattern_;
  const Ops* m_ops_;
  void* m_handle_;
  std::shared_ptr<const void> m_keep_alive_;  ///< the plugin's dlopen handle
  Options m_opts_;
};

using SymbolicPtr = std::shared_ptr<const Symbolic>;

/// Analyse `pattern` with `backend`.  `invalid` for a malformed pattern
/// or `opts` (pivot_tolerance not finite or < 0; growth_limit not 0 and
/// not >= 1).
[[nodiscard]] Expected<SymbolicPtr> analyze(Backend backend,
                                            Pattern pattern,
                                            const Options& opts = {});

/// A thread-safe store of analysed patterns: pool tasks that meet the
/// same pattern share one read-only `Symbolic` (one analysis, one copy
/// of the ordering) and keep their own `Numeric`.  A lookup locks a
/// mutex once and compares patterns (O(nnz)); it is meant for structure
/// changes, not for every factor.  At most `capacity` entries are kept
/// (later patterns are analysed but not stored).  The analysis is
/// deterministic, so which task stored an entry does not matter.
class SymbolicCache
{
public:
  explicit SymbolicCache(std::size_t capacity = 64)
      : m_capacity_(capacity)
  {
  }
  [[nodiscard]] Expected<SymbolicPtr> get(Backend backend,
                                          const Pattern& pattern,
                                          const Options& opts = {});
  [[nodiscard]] std::size_t size() const;
  [[nodiscard]] long hits() const;

private:
  mutable std::mutex m_mutex_;
  std::vector<SymbolicPtr> m_items_;
  std::size_t m_capacity_;
  long m_hits_ {0};
};

struct NumericStats
{
  long factors {0};  ///< factor (with pivoting) calls
  long refactors {0};  ///< refactor (same pivots) calls
  long solves {0};
  double factor_seconds {0.0};  ///< factor + refactor (`profile` only)
  double solve_seconds {0.0};  ///< (`profile` only)
};

/// Per-thread numeric factors of one `Symbolic`.
class Numeric
{
public:
  explicit Numeric(SymbolicPtr symbolic) noexcept;
  ~Numeric();
  Numeric(const Numeric&) = delete;
  Numeric& operator=(const Numeric&) = delete;
  Numeric(Numeric&& other) noexcept;
  Numeric& operator=(Numeric&& other) noexcept;

  /// Factor with pivoting; `values` in the pattern's CSC order.
  [[nodiscard]] Expected<> factor(std::span<const double> values);
  /// Refactor with the pivot sequence of the last `factor` (a `factor`
  /// when there is none).  Returns `singular` / `tiny_pivot` when that
  /// sequence no longer fits: the caller calls `factor`.
  [[nodiscard]] Expected<> refactor(std::span<const double> values);
  /// Solve A x = rhs in place.
  [[nodiscard]] Expected<> solve(std::span<double> rhs);

  [[nodiscard]] bool factored() const noexcept { return m_factored_; }
  /// Bytes of the factors and every workspace of this object.
  [[nodiscard]] std::size_t memory_bytes() const noexcept;
  /// nnz(L + U) (the diagonal counted once).
  [[nodiscard]] std::size_t fill_nnz() const noexcept;
  [[nodiscard]] const NumericStats& stats() const noexcept { return m_stats_; }
  [[nodiscard]] const SymbolicPtr& symbolic() const noexcept
  {
    return m_symbolic_;
  }

private:
  void release() noexcept;
  SymbolicPtr m_symbolic_;
  const Symbolic::Ops* m_ops_ {nullptr};
  void* m_handle_ {nullptr};
  bool m_factored_ {false};
  NumericStats m_stats_ {};
};

struct BackendInfo
{
  Backend backend {Backend::builtin};
  bool available {false};
  std::string version {};  ///< library version, when known
  std::string license {};
  std::string location {};  ///< plugin path / "compiled in"
  std::string note {};  ///< why it is unavailable
};

/// Why the sparse LU plugin file @p path must not be dlopen'ed: the same
/// pre-load integrity checks as the LP / NLP plugin registries (insecure
/// location, ELF build-id vs its `.build-id` manifest under the plugin
/// check policy).  Empty when it may be loaded; a `warning`-mode finding
/// is logged and still allowed.
[[nodiscard]] std::string plugin_preload_refusal(
    const std::filesystem::path& path);

/// Every backend, available or not (the plugins are probed once).
[[nodiscard]] const std::vector<BackendInfo>& available_backends();
[[nodiscard]] bool is_available(Backend b);

/// The documented `auto` rule (see docs/planning-options.md,
/// `ac_check_linear_solver`): the backend for an n x n system solved by
/// `threads` concurrent tasks, among the available ones.
[[nodiscard]] Backend choose_auto(int n, int threads);

}  // namespace gtopt::sparse_lu
