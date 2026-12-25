/**
 * @file      merge_by_uid.hpp
 * @brief     The one merge rule of multi-file cases (gtopt, gtopt-stability
 *            and their GUIs): arrays merged by uid
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A gtopt case is a set of JSON files merged in order (planning files,
 * dynamic data, protection libraries, event files).  The rule, written
 * once here and exercised by the shared fixture
 * `test/fixtures/merge_by_uid/cases.json` (C++ and Python run the same
 * cases):
 *
 * 1. A member named `*_array` holding an array, at any object depth
 *    (`system.bus_array`, `event_array`), is merged **by uid**: an element
 *    (an object with a non-null `uid`) has ONE definition per array.
 *    A repeat with the same canonical content (RFC 8785 text with null
 *    members dropped: `{"d": null}` == `{}`, `1.0` == `1`, member order
 *    free) is the same element and is dropped; a different one is a
 *    `uid_conflict`.  So the file order can never change an element.
 * 2. Within ONE array, one `name` on two uids from two different files
 *    is a `name_conflict`.  The same name in two different arrays is
 *    legal (a bus and a generator may both be called "b1"), and so is a
 *    repeated name inside one file (block names repeat per stage; the
 *    typed validator owns single-file rules).
 * 3. Annotation arrays (`provenance_array`, `unmapped_array`,
 *    `network_repair_array` by default) and elements without a uid are
 *    appended verbatim: they may repeat on purpose (their `uid` names the
 *    element they describe, e.g. two repairs of one line, or a bus and a
 *    line with the same uid).
 * 4. Any other member is merged field by field: objects recursively, any
 *    other value replaced by the later file.  A null never overrides and
 *    never deletes (null == absent; there is no deletion).
 * 5. Structure clashes are a `type_conflict`: an object against a
 *    non-object, an array against a non-array.  Scalars of different JSON
 *    types replace each other (a field may be a number or a file name).
 *
 * Every problem is collected (not only the first); a conflicting element
 * stays out of the merged document, the first definition wins.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/json_canonical.hpp>
#include <gtopt/resource_limits.hpp>

namespace gtopt
{

/// What went wrong in a merge.
enum class MergeIssueKind : std::uint8_t
{
  uid_conflict,  ///< one uid, two different definitions in one array
  name_conflict,  ///< one name on two uids in one array
  type_conflict,  ///< object / array / scalar structure clash
  invalid_json,  ///< a file that is not a JSON object
};

[[nodiscard]] std::string_view to_string(MergeIssueKind kind) noexcept;

/// One merge problem.
struct MergeIssue
{
  MergeIssueKind kind {MergeIssueKind::uid_conflict};
  /// Dotted path of the array or member (`system.bus_array`).
  std::string path {};
  /// Canonical text of the uid (empty when not an element problem).
  std::string uid {};
  std::string name {};
  std::string first_file {};
  std::string second_file {};
  std::string message {};
};

/// Where an element of the merged document comes from.
struct MergeOrigin
{
  std::string path {};  ///< dotted path of the array
  std::string uid {};  ///< canonical uid text
  std::string file {};
};

/// Knobs of the rule (the defaults are the rule).
struct MergeByUidOptions
{
  /// Arrays appended verbatim (rule 3).
  std::vector<std::string> annotation_arrays {
      "provenance_array",
      "unmapped_array",
      "network_repair_array",
  };
};

/// Merges files one by one with the rule above.
class CaseMerger
{
public:
  explicit CaseMerger(MergeByUidOptions options = {});

  /// Merge the JSON text of @p file.  A text that is not a JSON object is
  /// an `invalid_json` issue (and the error returned); the merge goes on.
  std::expected<void, std::string> add_text(std::string_view text,
                                            std::string_view file);

  /// Merge an already parsed document (must be an object); its elements
  /// are moved into the merged case.
  void add(jcs::JsonNode doc, std::string_view file);

  [[nodiscard]] bool ok() const noexcept { return m_issues_.empty(); }
  [[nodiscard]] const std::vector<MergeIssue>& issues() const noexcept
  {
    return m_issues_;
  }
  [[nodiscard]] const std::vector<MergeOrigin>& elements() const noexcept
  {
    return m_elements_;
  }
  /// The merged document (conflicting elements left out).
  [[nodiscard]] const jcs::JsonNode& merged() const noexcept
  {
    return m_merged_;
  }
  /// The merged document in JCS member order, numbers as written in the
  /// inputs (`WriteOptions::raw_numbers`): a typed parse of it reads the
  /// same values as a parse of the input files.  `jcs::write(merged())`
  /// is the fully canonical form.
  [[nodiscard]] std::string merged_text() const;

  /// The whole result as one JSON object (JCS order, input number tokens;
  /// `uid` is the uid's JSON text):
  /// `{"elements":[{"file","path","uid"}...],"issues":[{"first_file",
  /// "kind","message","name","path","second_file","uid"}...],
  /// "merged":{...},"ok":bool}` (the `gtopt --dump-case` output).
  [[nodiscard]] std::string report_json() const;

private:
  struct Seen
  {
    std::string canonical;
    std::string file;
  };
  struct ArrayState
  {
    std::map<std::string, Seen, std::less<>> uids;  ///< uid -> definition
    /// name -> (uid, file)
    std::map<std::string, std::pair<std::string, std::string>, std::less<>>
        names;
  };

  /// Both move the values they take out of @p src.
  void merge_object(jcs::JsonNode& dst,
                    jcs::JsonNode& src,
                    const std::string& path,
                    std::string_view file);
  void merge_array(jcs::JsonNode& dst,
                   jcs::JsonNode& src,
                   const std::string& path,
                   std::string_view key,
                   std::string_view file);
  void issue(MergeIssue i);

  MergeByUidOptions m_options_;
  jcs::JsonNode m_merged_ {jcs::JsonNode::make_object()};
  std::map<std::string, ArrayState, std::less<>> m_arrays_;
  /// dotted member path -> file that set it (scalars / non-uid arrays)
  std::map<std::string, std::string, std::less<>> m_field_files_;
  std::vector<MergeIssue> m_issues_;
  std::vector<MergeOrigin> m_elements_;
};

/// Read and merge @p files in order (plain or compressed JSON, as
/// `read_text_file` reads them).  Unreadable files are an error.
[[nodiscard]] std::expected<CaseMerger, std::string> merge_case_files(
    std::span<const std::filesystem::path> files,
    MergeByUidOptions options = {},
    std::optional<std::uint64_t> max_bytes =
        ResourceLimits::default_max_input_file_size);

}  // namespace gtopt
