/**
 * @file      element_origin.hpp
 * @brief     The case file each loaded System element came from
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A gtopt case is a set of files: planning JSONs merged in order (the
 * command line plus their `system.system_files` fragments) and the PAMPL /
 * JSON `user_constraint_file(s)` they name.  `ElementOrigins` remembers,
 * for each element loaded from one of them, the basename of that file
 * (`laja_water_rights.json`, `laja.pampl`).  It is an internal table of
 * `System` (`System::element_origins`) and is what the cascade's per-level
 * `exclude_files` / `only_files` filter reads (`case_file_filter.hpp`).
 *
 * The pre-solve snapshot `gtopt_state.json` holds the whole case in one
 * file.  When a cascade level uses the filter, the snapshot also carries
 * the table (`Planning::element_origins`, a list of `ElementOriginRecord`),
 * so its replay filters the same elements.
 *
 * An element is keyed by (array, uid, name): the `<class>_array` JSON key
 * it lives in, its uid (`unknown_uid` for classes without one, e.g.
 * `UserParam`) and its name.  An element defined identically by two files
 * (a PAMPL param re-declared with the same value) records both files.
 * Elements that gtopt synthesises after loading have no origin.
 */

#pragma once

#include <compare>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/// Identity of an element in `ElementOrigins`.
struct ElementOriginKey
{
  std::string array {};  ///< JSON key of the array (`flow_right_array`)
  Uid uid {unknown_uid};  ///< element uid; `unknown_uid` when it has none
  Name name {};  ///< element name (empty when it has none)

  [[nodiscard]] auto operator<=>(const ElementOriginKey&) const = default;
  [[nodiscard]] bool operator==(const ElementOriginKey&) const = default;
};

/// One element of the origin table as written in `gtopt_state.json`.
struct ElementOriginRecord
{
  Name array {};  ///< JSON key of the array (`flow_right_array`)
  OptUid uid {};  ///< element uid; unset when it has none
  OptName name {};  ///< element name; unset when it has none
  /// Basenames of the files that define it; empty = synthesised by gtopt.
  std::vector<Name> files {};
};

/// Origin table: element -> basenames of the files that define it.
class ElementOrigins
{
public:
  /// Record that @p file defines the element (@p array, @p uid, @p name).
  /// Only the basename of @p file is kept.  Repeats are ignored.
  void add(std::string_view array,
           Uid uid,
           std::string_view name,
           std::string_view file);

  /// Replace the files of the element by @p files; an empty list leaves it
  /// without origin.
  void set(std::string_view array,
           Uid uid,
           std::string_view name,
           const std::vector<std::string>& files);

  /// The files defining the element, or nullptr when it has no origin.
  [[nodiscard]] const std::vector<std::string>* files_of(
      std::string_view array, Uid uid, std::string_view name) const;

  /// Every file recorded, sorted, without repeats.
  [[nodiscard]] std::set<std::string> files() const;

  /// Merge @p other into this table (the files of a shared key are
  /// united).
  void merge(ElementOrigins other);

  [[nodiscard]] bool empty() const noexcept { return m_origins_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return m_origins_.size(); }

  /// Basename of a path (`dir/laja.pampl` -> `laja.pampl`).
  [[nodiscard]] static std::string basename(std::string_view file);

private:
  std::map<ElementOriginKey, std::vector<std::string>> m_origins_ {};
};

}  // namespace gtopt
