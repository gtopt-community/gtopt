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

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <gtopt/index_type.hpp>
#include <gtopt/index_vector.hpp>
#include <gtopt/strict_index.hpp>

namespace gtopt::sparse_lu
{

// One index width for the whole layer, `gtopt::Index` (std::int32_t,
// gtopt/index_type.hpp): dimensions, CSC offsets, row / column indices,
// scatter slots and pivot positions, the width KLU / SuperLU / Eigen
// take.  A `valid` pattern has n < INT32_MAX and nnz <= INT32_MAX.
// `std::size_t` stays for container sizes and byte counts only.
//
// Index domains (strict_index.hpp), typed where they cross the public
// API (`Error::col`, `PatternBuilder<>`): an LU row / column of the
// caller's (original) order, a CSC slot (the position of a value in the
// pattern's CSC order) and an entry ordinal (the k-th `add`).  A pivot
// position of a backend's permuted order never leaves its plugin.  The
// `Pattern` arrays and the plugin ABI (`Symbolic::Ops`) stay raw
// `Index`, converted once in sparse_lu.cpp.
struct LuRowTag
{
};
struct LuColTag
{
};
struct CscSlotTag
{
};
struct EntryOrdTag
{
};
using LuRow = Idx<LuRowTag>;  ///< row of A, caller's order
using LuCol = Idx<LuColTag>;  ///< column of A, caller's order
using CscSlot = Idx<CscSlotTag>;  ///< position in the CSC value array
using EntryOrd = Idx<EntryOrdTag>;  ///< k-th PatternBuilder::add
using RawIdx = Idx<RawTag>;  ///< the untyped domain (raw `Index`)

enum class Backend : std::uint8_t
{
  builtin,  ///< static-pivot up-looking LU (always present)
  klu,  ///< SuiteSparse KLU (BTF + AMD, partial pivoting), plugin
  eigen,  ///< Eigen SparseLU (COLAMD, supernodal), compiled in
  superlu,  ///< SuperLU serial (COLAMD, supernodal), plugin
};

/// "builtin", "klu", "eigen", "superlu".
[[nodiscard]] std::string_view backend_name(Backend b) noexcept;
/// The backend named `name` (ASCII case-insensitive), or nullopt.
[[nodiscard]] std::optional<Backend> parse_backend(
    std::string_view name) noexcept;

enum class Status : std::uint8_t
{
  ok,
  singular,  ///< structurally or numerically singular (zero pivot)
  tiny_pivot,  ///< a pivot failing `Options::pivot_mode` / a NaN or Inf
               ///< pivot (builtin), rcond too small (KLU)
  invalid,  ///< bad pattern / sizes / call order
  unavailable,  ///< backend not built or its plugin not found
  out_of_memory,
  failed,  ///< any other library error
  /// element growth above `Options::growth_limit` (builtin): the pivots
  /// passed, the static order is unstable; re-pivot (another backend)
  /// or take the dense LU.  Appended: the values above keep their ABI
  /// numbers.
  growth,
};

struct Error
{
  Status status {Status::failed};
  /// The failing column of A in the caller's (original) order, when the
  /// backend knows it, for every backend: builtin (static order: pivot
  /// k is column k; for `growth`, the row of max|U|, which is the same
  /// position), KLU (`singular_col`), SuperLU (its permuted column
  /// mapped back through perm_c).  Eigen reports none.
  MaybeIdx<LuColTag> col {};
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
  Index n {0};
  /// Index domains (all `Index` until the typed-index design lands):
  /// col_ptr[j], j an LU column in [0, n], is the first CSC slot of
  /// column j; row_idx[q], q a CSC slot in [0, nnz), is the LU row of
  /// that entry.  A value vector is indexed by CSC slot.
  IndexVector<Index> col_ptr {};
  IndexVector<Index> row_idx {};

  [[nodiscard]] Index nnz() const noexcept { return row_idx.size(); }
  [[nodiscard]] bool operator==(const Pattern&) const = default;
};

namespace detail
{
/// One `PatternBuilder` entry, raw (row, col).
struct RawEntry
{
  Index row;  ///< LU row
  Index col;  ///< LU column
};
/// The untyped core of `PatternBuilder::finish` (sparse_lu.cpp): the
/// pattern of the n x n entries and `slot[k]`, the CSC slot of entry k.
[[nodiscard]] Pattern finish_pattern(Index n,
                                     ISpan<const RawEntry> entries,
                                     IndexVector<Index>& slot);
}  // namespace detail

/// Builds a `Pattern` from the (row, col) entries in the order an
/// assembly loop produces them (duplicates allowed) and the scatter map
/// `slot[k]` = CSC slot of the k-th entry, so every later assembly with
/// the same sequence writes `values[slot[k]] += v_k` directly.
///
/// Typed by the row and column domains (default the LU's own; the AC
/// Newton code will use its equation / unknown domains): `add(RowD,
/// ColD)` returns the `EntryOrd`, and the slot map is an
/// `IndexVector<EntryOrd, CscSlot>`.  `PatternBuilder<RawIdx, RawIdx>`
/// (`RawPatternBuilder`) takes and returns raw `Index`, for the callers
/// not migrated yet.
///
/// n is the square dimension (rows and columns).  A negative n or an
/// entry outside [0, n) x [0, n) builds no CSC: the returned pattern has
/// an empty `col_ptr` (`analyze` -> `invalid`); the raw slot map is all
/// -1, the typed one is empty (no valid CscSlot exists).
template<class RowD = LuRow, class ColD = LuCol>
class PatternBuilder
{
  static constexpr bool raw =
      std::same_as<RowD, RawIdx> && std::same_as<ColD, RawIdx>;
  static_assert(raw
                    || (!std::same_as<RowD, RawIdx>
                        && !std::same_as<ColD, RawIdx>),
                "PatternBuilder: both domains raw or both typed");

public:
  using row_type = std::conditional_t<raw, Index, RowD>;
  using col_type = std::conditional_t<raw, Index, ColD>;
  using entry_type = std::conditional_t<raw, Index, EntryOrd>;
  using count_type = std::conditional_t<raw, Index, Count<EntryOrdTag>>;
  using slot_map = std::
      conditional_t<raw, IndexVector<Index>, IndexVector<EntryOrd, CscSlot>>;

  explicit PatternBuilder(Index n)
      : m_n_(n)
  {
  }
  /// Not noexcept: it allocates (std::bad_alloc) and IndexVector throws
  /// std::length_error past INT32_MAX entries.  Returns the entry's
  /// ordinal, its key in the slot map.
  entry_type add(row_type row, col_type col)
  {
    const Index k = m_entries_.push_back({
        .row = index_detail::raw_of(row),
        .col = index_detail::raw_of(col),
    });
    return entry_type {k};
  }
  [[nodiscard]] count_type size() const noexcept
  {
    return count_type {m_entries_.size()};
  }
  /// The pattern and the scatter map (one slot per `add`).
  [[nodiscard]] Pattern finish(slot_map& slot) const
  {
    if constexpr (raw) {
      return detail::finish_pattern(m_n_, m_entries_, slot);
    } else {
      IndexVector<Index> raw_slot;
      auto p = detail::finish_pattern(m_n_, m_entries_, raw_slot);
      slot.clear();
      if (!p.col_ptr.empty()) {
        slot.reserve(Count<EntryOrdTag> {raw_slot.size()});
        for (const Index q : raw_slot) {
          slot.push_back(CscSlot {q});  // the one raw -> CscSlot point
        }
      }
      return p;
    }
  }

private:
  Index m_n_;
  IndexVector<detail::RawEntry> m_entries_;
};

/// The untyped builder (raw `Index` rows, columns and slots).
using RawPatternBuilder = PatternBuilder<RawIdx, RawIdx>;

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
/// The pivot mode named `name` (ASCII case-insensitive), or nullopt.
[[nodiscard]] std::optional<PivotMode> parse_pivot_mode(
    std::string_view name) noexcept;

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
  /// the factor fails with `growth` at the row holding max|U| (the
  /// caller re-pivots or takes the dense LU): catches Wilkinson-type
  /// growth (2^{n−1}) that no single pivot test sees.  0 = off; otherwise
  /// >= 1 (`analyze` returns `invalid`).  With `relative` it costs one
  /// comparison per row (the row maxima are already there); with
  /// `absolute` it adds the |·| scan of A and U.
  double growth_limit {1e8};
  /// Iterative refinement of `Numeric::solve(values, rhs)` /
  /// `solve_transpose(values, rhs)` (every backend; the facade does it on
  /// the factors in place): at most `refine_max_iter` corrections
  /// x += A^-1 (b − A x), each judged by the componentwise backward error
  /// berr = max_i |r_i| / (|A||x| + |b|)_i (Oettli–Prager; Arioli,
  /// Demmel and Duff 1989).  Stops when berr <= `refine_tol`, when a
  /// correction does not halve berr, or after `refine_max_iter`; a
  /// correction that does not lower berr is undone, so the returned x
  /// never has a larger berr than the plain solve.  0 (default): off, the
  /// two-argument solves are the plain ones bit for bit.  Must be >= 0.
  std::int32_t refine_max_iter {0};
  /// The berr target of the refinement (finite, >= 0); default eps.
  double refine_tol {std::numeric_limits<double>::epsilon()};
  /// Builtin, static-pivot perturbation (Li & Demmel, SuperLU_DIST): a
  /// finite pivot failing the `relative` test, |d_k| <= tol·s_k, is
  /// replaced by sign(d_k)·sqrt(eps)·s_k (s_k = max(max_j |a_kj|,
  /// max_{j>k} |u_kj|), the scale of the test; the sign of d_k, -0
  /// included, by std::copysign), at most
  /// `perturbation_limit` times per factor; beyond it, and for a NaN /
  /// Inf pivot or an all-zero row (s_k = 0), the factor fails as without
  /// it.  The factors are then those of A + E, E diagonal with
  /// |e_kk| <= sqrt(eps)·s_k: the solves need a correction, so the option
  /// requires `refine_max_iter` >= 1 or `caller_refines` (`analyze`
  /// returns `invalid` otherwise), `pivot_mode` relative and
  /// `pivot_tolerance` < sqrt(eps).  Count: `NumericStats::
  /// last_perturbations`.  false (default): off, the factor of before.
  /// Ignored by the pivoting backends.
  bool pivot_perturbation {false};
  /// The most perturbed pivots per factor (>= 1 with the perturbation):
  /// a few isolated tiny pivots are perturbed, a structurally rank-
  /// deficient matrix (an island, a collapse point) still fails.
  std::int32_t perturbation_limit {32};
  /// The caller corrects every solve itself (its own refinement, or a
  /// Krylov method preconditioned by these factors, e.g. FGMRES): allows
  /// `pivot_perturbation` with `refine_max_iter` 0.
  bool caller_refines {false};
  /// Builtin, optional 2x2 block pivots on caller-declared pairs: each
  /// entry k declares rows / columns (k, k+1) of the static order a pair
  /// (gtopt-stability: a bus's Vr / Vi, a machine's delta / omega).  When
  /// the scalar pivot d_k fails the `relative` test, the 2x2 block B of
  /// rows k, k+1 (eliminated by the rows before k only) is the pivot if
  /// |det B| > pivot_tolerance · s_k · s_{k+1} (the row scales of the
  /// test; invariant under row scaling); it is factored with partial
  /// pivoting inside the block (Bunch–Kaufman style, the complex Y_kk
  /// pivot of a bus).  If the block fails too, the scalar remedies
  /// follow (perturbation, else the factor fails at k).  `analyze` adds
  /// the union of each pair's patterns to the symbolic structure, so the
  /// fill may grow a little; a pair whose block is never used costs only
  /// that.  Requirements (`invalid` otherwise): strictly increasing, k in
  /// [0, n − 2], pairs disjoint (next k >= k + 2), `pivot_mode` relative.
  /// Empty (default): off, the factor and the solves of before.  Ignored
  /// by the pivoting backends.
  std::vector<Index> block_pivot_starts {};

  [[nodiscard]] bool operator==(const Options&) const = default;
};

/// The immutable, shareable analysis of one pattern.
class Symbolic
{
public:
  struct Ops;  ///< backend function table (sparse_lu_backend.hpp)

  /// Frees a backend's symbolic handle through its table.
  struct SymbolicDeleter
  {
    const Ops* ops {nullptr};
    void operator()(void* handle) const noexcept;
  };
  /// Frees a backend's numeric handle through its table.
  struct NumericDeleter
  {
    const Ops* ops {nullptr};
    void operator()(void* handle) const noexcept;
  };

  Symbolic(Backend backend,
           Pattern pattern,
           const Ops* ops,
           void* handle,
           Options opts) noexcept;
  Symbolic(const Symbolic&) = delete;  // shared read-only through SymbolicPtr;
                                       // the backend handle is unique
  Symbolic& operator=(const Symbolic&) =
      delete;  // shared read-only through SymbolicPtr; the backend handle is
               // unique
  Symbolic(Symbolic&&) =
      delete;  // immutable after analyze and shared by address (SymbolicPtr)
  Symbolic& operator=(Symbolic&&) =
      delete;  // immutable after analyze and shared by address (SymbolicPtr)

  [[nodiscard]] Backend backend() const noexcept { return m_backend_; }
  [[nodiscard]] const Pattern& pattern() const noexcept { return m_pattern_; }
  [[nodiscard]] const Options& options() const noexcept { return m_opts_; }
  /// Bytes of the backend's symbolic object (ordering, etree, ...).
  [[nodiscard]] std::size_t memory_bytes() const noexcept;
  [[nodiscard]] const Ops* ops() const noexcept { return m_ops_; }
  [[nodiscard]] const void* handle() const noexcept { return m_handle_.get(); }

private:
  Backend m_backend_;
  Pattern m_pattern_;
  const Ops* m_ops_;
  /// freed through `m_ops_` (a plugin stays loaded for the whole
  /// process: the registry never dlcloses, see sparse_lu.cpp)
  std::unique_ptr<void, SymbolicDeleter> m_handle_;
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
  [[nodiscard]] std::int32_t hits() const;

private:
  struct Item
  {
    std::uint64_t key;  ///< hash of (backend, options, pattern)
    SymbolicPtr symbolic;
  };
  mutable std::mutex m_mutex_;
  std::vector<Item> m_items_;
  std::size_t m_capacity_;
  std::int32_t m_hits_ {0};
};

struct NumericStats
{
  std::int32_t factors {0};  ///< factor (with pivoting) calls
  std::int32_t refactors {0};  ///< refactor (same pivots) calls
  std::int32_t solves {0};  ///< triangular solves (refinement included)
  double factor_seconds {0.0};  ///< factor + refactor (`profile` only)
  double solve_seconds {0.0};  ///< (`profile` only)
  /// Refinement (`Options::refine_max_iter` > 0): solves that refined,
  /// corrections over all of them, and of the last refined solve the
  /// corrections tried, berr of the plain solve and berr returned
  /// (-1: no refined solve yet).
  std::int32_t refined_solves {0};
  std::int32_t refine_steps {0};
  std::int32_t last_refine_steps {0};
  double last_berr_initial {-1.0};
  double last_berr {-1.0};
  /// `Options::pivot_perturbation` (builtin): pivots perturbed by the
  /// last factor / refactor, and over all of them.
  std::int32_t last_perturbations {0};
  std::int32_t perturbations {0};
  /// `Options::block_pivot_starts` (builtin): 2x2 block pivots used by
  /// the last factor / refactor, and over all of them.
  std::int32_t last_block_pivots {0};
  std::int32_t block_pivots {0};
  /// Element growth of the builtin factors, computed from the row maxima
  /// the pivot tests already take (no extra pass, no memory): whenever
  /// `pivot_mode` is relative or `growth_limit` > 0 (the defaults), else
  /// -1.  `last_growth` = max|U| / max|A| (U with its diagonal; a 2x2
  /// block counts its four entries), also for a factor that fails its
  /// growth test, -1 for one that fails a pivot first; `max_growth` the
  /// largest over all factors; `last_row_growth` = max_k max(|d_k|,
  /// max_j |u_kj|) / max_j |a_kj| (row-scale invariant, as the pivot
  /// test) at row `last_row_growth_row`.  A diagonal matrix gives 1.
  double last_growth {-1.0};
  double max_growth {-1.0};
  double last_row_growth {-1.0};
  Index last_row_growth_row {-1};
};

/// Per-thread numeric factors of one `Symbolic`.
class Numeric
{
public:
  /// Rule of zero: the numeric handle is a unique_ptr freed through the
  /// backend table; a moved-from Numeric has no symbolic and no handle
  /// (`factored()` false, every call `invalid`).  Self move-assignment
  /// keeps the state.
  explicit Numeric(SymbolicPtr symbolic) noexcept;

  /// Factor with pivoting; `values` in the pattern's CSC order.
  [[nodiscard]] Expected<> factor(std::span<const double> values);
  /// Refactor with the pivot sequence of the last `factor` (a `factor`
  /// when there is none).  Returns `singular` / `tiny_pivot` when that
  /// sequence no longer fits: the caller calls `factor`.
  [[nodiscard]] Expected<> refactor(std::span<const double> values);
  /// Solve A x = rhs in place.
  [[nodiscard]] Expected<> solve(std::span<double> rhs);
  /// Solve A^T x = rhs in place, on the factors of the last `factor` /
  /// `refactor`: the transposed triangular sweeps (U^T, then L^T) with
  /// the row / column permutations applied in reverse.  O(nnz(L + U)),
  /// no factor, no allocation (the builtin backend and KLU; SuperLU uses
  /// the workspace of `solve`).  For condition estimators (Hager–Higham
  /// needs A^-T), adjoints and sensitivities.  Backends: builtin, KLU
  /// (klu_tsolve), SuperLU (its own transposed supernodal sweep); Eigen
  /// returns `unavailable`.  Counted in `NumericStats::solves`; same
  /// threading contract as `solve` (the Numeric's own thread).
  [[nodiscard]] Expected<> solve_transpose(std::span<double> rhs);
  /// Solve A x = rhs in place with the iterative refinement of
  /// `Options::refine_max_iter` against A = `values` (the pattern's CSC
  /// order; normally the values of the last factor, or a newer matrix of
  /// the same pattern, whose solution the stale factors then approach).
  /// Off (`refine_max_iter` 0): `solve(rhs)` bit for bit, `values` only
  /// checked for its size.  On: allocates its workspace (4 vectors of n)
  /// on the first call only; berr and the steps go to `stats()`.
  [[nodiscard]] Expected<> solve(std::span<const double> values,
                                 std::span<double> rhs);
  /// A^T x = rhs with the same refinement (residual b − A^T x, berr with
  /// |A^T||x| + |b|); off: `solve_transpose(rhs)` bit for bit.
  [[nodiscard]] Expected<> solve_transpose(std::span<const double> values,
                                           std::span<double> rhs);

  [[nodiscard]] bool factored() const noexcept
  {
    return m_factored_ && m_handle_ != nullptr;
  }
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
  /// One triangular solve (A or A^T) through the backend table: counted
  /// and timed, no argument checks (the callers made them).
  [[nodiscard]] Status raw_solve(std::span<double> rhs, bool transpose);
  /// The builtin backend's per-factor counters into `m_stats_`.
  void note_builtin_factor() noexcept;
  [[nodiscard]] Expected<> refined_solve(std::span<const double> values,
                                         std::span<double> rhs,
                                         bool transpose);

  /// declared before m_handle_: the numeric object is freed first
  SymbolicPtr m_symbolic_;
  std::unique_ptr<void, Symbolic::NumericDeleter> m_handle_;
  bool m_factored_ {false};
  NumericStats m_stats_ {};
  /// refinement workspace (b, r, |A||x| + |b|, the previous x): sized
  /// on the first refined solve
  std::vector<double> m_ref_b_ {}, m_ref_r_ {}, m_ref_den_ {}, m_ref_x_ {};
};

/// y = A x, or y = A^T x with `transpose`, A = `values` in the CSC order
/// of `p`.  Sizes: values nnz, x and y n (unchecked: the caller's).
void multiply(const Pattern& p,
              std::span<const double> values,
              std::span<const double> x,
              std::span<double> y,
              bool transpose = false) noexcept;

/// The componentwise backward error of x as a solution of A x = b (A^T x
/// = b with `transpose`): max_i |b − A x|_i / (|A||x| + |b|)_i (Oettli–
/// Prager), 0/0 read as 0, a nonzero residual over a zero denominator or
/// any NaN / Inf as +Inf.  Allocates two vectors of n; nullopt on a size
/// mismatch.
[[nodiscard]] std::optional<double> backward_error(
    const Pattern& p,
    std::span<const double> values,
    std::span<const double> x,
    std::span<const double> b,
    bool transpose = false);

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
/// The registry entry of `b`; a value outside the enum (a cast from an
/// untrusted integer) gets an unavailable "unknown backend" entry.
[[nodiscard]] BackendInfo backend_info(Backend b);

/// The documented `auto` rule (see docs/planning-options.md,
/// `ac_check_linear_solver`): the backend for an n x n system solved by
/// `threads` concurrent tasks, among the available ones.
[[nodiscard]] Backend choose_auto(Index n, int threads);

}  // namespace gtopt::sparse_lu
