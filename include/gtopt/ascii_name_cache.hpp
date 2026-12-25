/**
 * @file      ascii_name_cache.hpp
 * @brief     Lazy (class, uid) -> ASCII-fied element name cache for LP labels
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The cache behind `lp_label_style = extended` (issue #508,
 * the LP extended-labels design note §6).  It reads the AMPL
 * element-name registry of `SimulationLP` (`(snake_case class, name) ->
 * uid`, filled once by `register_all_ampl_element_names`) and inverts it
 * into `(snake_case class, uid) -> asciify(name)`.
 *
 * Lazy: construction stores one reference and default-constructs empty
 * containers; nothing is built until the first `lookup`, which only a
 * label render under `LpLabelStyle::extended` performs.  A run that
 * renders no label, or renders them `compact`, never populates it.
 *
 * Thread safety: the populate runs once under `std::call_once`; every
 * later `lookup` is a read of immutable data (SDDP / cascade cells render
 * labels concurrently).  The registry must be complete before the first
 * `lookup` — it is, since the registry is filled by the first `SystemLP`
 * constructor and labels are rendered only after an LP was built.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/ampl_variable.hpp>
#include <gtopt/basic_types.hpp>

namespace gtopt
{

class AsciiNameCache
{
public:
  /// Bind to @p names (not copied, not read until the first `lookup`).
  /// @p names must outlive the cache (`SimulationLP` owns both).
  explicit AsciiNameCache(const AmplElementNameMap& names) noexcept
      : m_names_(names)
  {
  }

  AsciiNameCache(const AsciiNameCache&) = delete;
  AsciiNameCache(AsciiNameCache&&) = delete;
  AsciiNameCache& operator=(const AsciiNameCache&) = delete;
  AsciiNameCache& operator=(AsciiNameCache&&) = delete;
  ~AsciiNameCache() = default;

  /// ASCII-fied name of element @p uid of class @p class_snake (snake_case,
  /// the registry convention: `"line"`, `"reservoir_production_factor"`).
  /// Empty when the pair is not registered or the name is empty — the
  /// caller then keeps the compact label.  Names of one class that ASCII-fy
  /// to the same text get `_<uid>` appended; others are unchanged.  The first
  /// call builds the cache; the view stays valid for the cache's lifetime.
  [[nodiscard]] std::string_view lookup(std::string_view class_snake,
                                        Uid uid) const;

  /// True once the first `lookup` built the cache (diagnostics / tests).
  [[nodiscard]] bool is_populated() const noexcept
  {
    return m_populated_.load(std::memory_order_acquire);
  }

  /// Number of cached names (0 before the first `lookup`).
  [[nodiscard]] std::size_t size() const noexcept
  {
    return is_populated() ? m_entries_.size() : 0;
  }

private:
  struct Entry
  {
    std::string_view class_snake {};
    Uid uid {unknown_uid};
    std::string_view ascii_name {};
  };

  void populate() const;
  /// Append the uid to the names two elements of one class share.
  void make_unique() const;

  const AmplElementNameMap& m_names_;
  mutable std::once_flag m_once_;
  mutable std::atomic<bool> m_populated_ {false};
  /// One arena holding every ASCII-fied name; reserved once, so the
  /// `ascii_name` views never dangle.
  mutable std::string m_arena_;
  /// Names made unique (`<ascii name>_<uid>`); stable addresses.
  mutable std::deque<std::string> m_unique_names_;
  /// Sorted by (class_snake, uid); probed by binary search.
  mutable std::vector<Entry> m_entries_;
};

}  // namespace gtopt
