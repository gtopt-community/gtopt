/**
 * @file      lp_label_check.hpp
 * @brief     Deferred (build-end) duplicate LP label detection
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Two columns (rows) with the same `(class_name, variable_name /
 * constraint_name, variable_uid, context)` 4-tuple produce the same LP
 * label: always a modelling bug.  `LinearProblem` can detect it eagerly,
 * one hash-map insert per `add_col` / `add_row`, or once at `flatten()`
 * with the functions below: one 64-bit label hash per column / row into a
 * vector, a stable radix sort of `(hash, index)`, and an exact label
 * comparison only inside runs of equal hashes.  Same detected set, and
 * the same reported pair (the earliest index at which a label repeats,
 * with the first index that carried it), without the two
 * multi-gigabyte, cache-missing hash maps of the eager path.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

/// The first repeated label of a column / row vector: the smallest index
/// `duplicate` whose label already appeared, and the index `first` that
/// carried it first.  This is exactly the pair the eager add-time check
/// reports (`first at col {first}, duplicate at col {duplicate}`).
struct DuplicateLabel
{
  std::size_t first {};
  std::size_t duplicate {};

  friend constexpr bool operator==(const DuplicateLabel&,
                                   const DuplicateLabel&) = default;
};

/// True when a column carries no identity at all (empty class and
/// variable name, `unknown_uid`, monostate context).  Such anonymous
/// columns are never checked (structural tests build unnamed cells).
[[nodiscard]] constexpr bool is_anonymous_label(const SparseCol& c) noexcept
{
  return c.class_name.empty() && c.variable_name.empty()
      && c.variable_uid == unknown_uid
      && std::holds_alternative<std::monostate>(c.context);
}

/// Row counterpart of `is_anonymous_label(const SparseCol&)`.
[[nodiscard]] constexpr bool is_anonymous_label(const SparseRow& r) noexcept
{
  return r.class_name.empty() && r.constraint_name.empty()
      && r.variable_uid == unknown_uid
      && std::holds_alternative<std::monostate>(r.context);
}

namespace detail
{

/// Test hook: when non-null, every label hash `h` of the deferred check
/// is replaced by `hook(h)` before the sort, so a unit test can force
/// hash collisions (e.g. `h & 3`, or a constant) and prove that only an
/// exact label match is reported.  Never set in production.
using LabelHashHook = std::uint64_t (*)(std::uint64_t) noexcept;

/// Install @p hook (nullptr = off); returns the previous hook.  Not
/// thread-safe with a concurrent check: tests only.
LabelHashHook set_label_hash_hook(LabelHashHook hook) noexcept;

/// The installed hook (nullptr when none).
[[nodiscard]] LabelHashHook label_hash_hook() noexcept;

/// Stable LSD radix sort of `(key, index)` pairs by key (16-bit digits,
/// passes whose digit is constant are skipped).  Equal keys keep their
/// input order.  Exposed for the unit tests.
struct LabelHashEntry
{
  std::uint64_t key {};
  std::uint32_t index {};

  friend constexpr bool operator==(const LabelHashEntry&,
                                   const LabelHashEntry&) = default;
};
void radix_sort_label_hashes(std::span<LabelHashEntry> entries);

/// Memo of string hashes keyed on the view's (pointer, size).  The class
/// and variable names of LP labels are views into a handful of static
/// strings, so almost every lookup hits and `std::hash<string_view>`
/// (`_Hash_bytes`) runs a few dozen times per LP instead of twice per
/// column.  A hit returns the hash of the same bytes (the labels are not
/// mutated during the check), so the memo never changes a hash value.
class StringHashMemo
{
public:
  [[nodiscard]] std::uint64_t operator()(std::string_view s) noexcept
  {
    if (s.empty()) {
      return 0x51ed270b27aa4c2dULL;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(s.data());
    auto& e = m_slots_[((addr >> 3U) ^ (addr >> 11U) ^ s.size()) & k_mask];
    if (e.data != s.data() || e.size != s.size()) {
      e.data = s.data();
      e.size = s.size();
      e.hash = std::hash<std::string_view> {}(s);
    }
    return e.hash;
  }

private:
  struct Slot
  {
    const char* data {nullptr};
    std::size_t size {0};
    std::uint64_t hash {0};
  };
  static constexpr std::size_t k_slots = 256;
  static constexpr std::size_t k_mask = k_slots - 1;
  std::array<Slot, k_slots> m_slots_ {};
};

[[nodiscard]] inline std::uint64_t context_hash(const LpContext& ctx) noexcept
{
  const auto h = std::visit(
      []<typename T>(const T& t) noexcept -> std::size_t
      {
        if constexpr (std::is_same_v<T, std::monostate>) {
          return 0;
        } else {
          return TupleHash {}(t);
        }
      },
      ctx);
  return detail::hash_combine(h, ctx.index());
}

template<typename Elem>
[[nodiscard]] std::string_view second_name(const Elem& e) noexcept
{
  if constexpr (std::is_same_v<Elem, SparseCol>) {
    return e.variable_name;
  } else {
    return e.constraint_name;
  }
}

template<typename Elem>
[[nodiscard]] bool same_label(const Elem& a, const Elem& b) noexcept
{
  return a.variable_uid == b.variable_uid && a.class_name == b.class_name
      && second_name(a) == second_name(b) && a.context == b.context;
}

template<typename Range>
[[nodiscard]] std::optional<DuplicateLabel> find_duplicate_label(
    const Range& elems)
{
  if (elems.size() < 2) {
    return std::nullopt;
  }
  const auto hook = label_hash_hook();

  std::vector<detail::LabelHashEntry> entries;
  entries.reserve(elems.size());
  StringHashMemo str_hash;
  for (std::size_t i = 0; i < elems.size(); ++i) {
    const auto& e = elems[i];
    if (is_anonymous_label(e)) {
      continue;
    }
    std::uint64_t h = str_hash(e.class_name);
    h = detail::hash_combine(h, str_hash(second_name(e)));
    h = detail::hash_combine(h, std::hash<Uid> {}(e.variable_uid));
    h = detail::hash_combine(h, context_hash(e.context));
    if (hook != nullptr) [[unlikely]] {
      h = hook(h);
    }
    entries.push_back(detail::LabelHashEntry {
        .key = h,
        .index = static_cast<std::uint32_t>(i),
    });
  }

  detail::radix_sort_label_hashes(entries);

  // Inside a run of equal hashes the indices ascend (stable sort), so
  // the first member equal to an earlier one is the run's smallest
  // duplicate, and the earlier member it matches first is the label's
  // first occurrence.  The run is left at that point: the eager check
  // throws at its first duplicate, so later ones are never reported.
  std::optional<DuplicateLabel> best;
  const auto n = entries.size();
  for (std::size_t lo = 0; lo < n;) {
    std::size_t hi = lo + 1;
    while (hi < n && entries[hi].key == entries[lo].key) {
      ++hi;
    }
    for (std::size_t k = lo + 1; k < hi; ++k) {
      const auto dup = entries[k].index;
      if (best && dup >= best->duplicate) {
        break;
      }
      bool found = false;
      for (std::size_t m = lo; m < k; ++m) {
        if (same_label(elems[entries[m].index], elems[dup])) {
          best = DuplicateLabel {
              .first = entries[m].index,
              .duplicate = dup,
          };
          found = true;
          break;
        }
      }
      if (found) {
        break;
      }
    }
    lo = hi;
  }
  return best;
}

}  // namespace detail

/// First repeated column label of @p cols (any random-access range of
/// `SparseCol`, e.g. `LinearProblem::get_cols()`), or nullopt when every
/// labelled column is unique.  Anonymous columns are skipped.
template<typename Range>
[[nodiscard]] std::optional<DuplicateLabel> find_duplicate_col_label(
    const Range& cols)
{
  return detail::find_duplicate_label(cols);
}

/// First repeated row label (see `find_duplicate_col_label`).
template<typename Range>
[[nodiscard]] std::optional<DuplicateLabel> find_duplicate_row_label(
    const Range& rows)
{
  return detail::find_duplicate_label(rows);
}

}  // namespace gtopt
