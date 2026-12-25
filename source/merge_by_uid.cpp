/**
 * @file      merge_by_uid.cpp
 * @brief     The multi-file case merge rule (see merge_by_uid.hpp)
 * @date      2026-12-07
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <string>
#include <tuple>
#include <utility>

#include <gtopt/compressed_text_file.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/merge_by_uid.hpp>

namespace gtopt
{

namespace
{

using jcs::JsonNode;

[[nodiscard]] bool is_uid_array_key(std::string_view key) noexcept
{
  return key.ends_with("_array");
}

[[nodiscard]] std::string join_path(std::string_view path, std::string_view key)
{
  return path.empty() ? std::string {key} : std::format("{}.{}", path, key);
}

[[nodiscard]] std::string_view kind_name(JsonNode::Kind k) noexcept
{
  switch (k) {
    case JsonNode::Kind::null:
      return "null";
    case JsonNode::Kind::boolean:
      return "boolean";
    case JsonNode::Kind::number:
      return "number";
    case JsonNode::Kind::string:
      return "string";
    case JsonNode::Kind::array:
      return "array";
    case JsonNode::Kind::object:
      return "object";
  }
  return "?";
}

/// Structure class of a value: object, array or scalar.
[[nodiscard]] int structure(JsonNode::Kind k) noexcept
{
  if (k == JsonNode::Kind::object) {
    return 0;
  }
  if (k == JsonNode::Kind::array) {
    return 1;
  }
  return 2;
}

constexpr jcs::WriteOptions canonical_options {.drop_null_members = true};
/// The merged case: input number tokens kept (see WriteOptions).
constexpr jcs::WriteOptions output_options {.raw_numbers = true};

}  // namespace

std::string_view to_string(MergeIssueKind kind) noexcept
{
  switch (kind) {
    case MergeIssueKind::uid_conflict:
      return "uid_conflict";
    case MergeIssueKind::name_conflict:
      return "name_conflict";
    case MergeIssueKind::type_conflict:
      return "type_conflict";
    case MergeIssueKind::invalid_json:
      return "invalid_json";
  }
  return "unknown";
}

CaseMerger::CaseMerger(MergeByUidOptions options)
    : m_options_(std::move(options))
{
}

void CaseMerger::issue(MergeIssue i)
{
  m_issues_.push_back(std::move(i));
}

std::expected<void, std::string> CaseMerger::add_text(std::string_view text,
                                                      std::string_view file)
{
  auto doc = jcs::parse(text);
  if (!doc) {
    auto msg = std::format("{}: {}", file, doc.error());
    issue(MergeIssue {
        .kind = MergeIssueKind::invalid_json,
        .second_file = std::string {file},
        .message = msg,
    });
    return std::unexpected(std::move(msg));
  }
  if (!doc->is_object()) {
    auto msg = std::format("{}: the top level is a JSON {}, not an object",
                           file,
                           kind_name(doc->kind));
    issue(MergeIssue {
        .kind = MergeIssueKind::invalid_json,
        .second_file = std::string {file},
        .message = msg,
    });
    return std::unexpected(std::move(msg));
  }
  add(std::move(*doc), file);
  return {};
}

void CaseMerger::add(JsonNode doc, std::string_view file)
{
  if (!doc.is_object()) {
    issue(MergeIssue {
        .kind = MergeIssueKind::invalid_json,
        .second_file = std::string {file},
        .message = std::format("{}: the top level is a JSON {}, not an object",
                               file,
                               kind_name(doc.kind)),
    });
    return;
  }
  merge_object(m_merged_, doc, {}, file);
}

// NOLINTNEXTLINE(misc-no-recursion)
void CaseMerger::merge_object(JsonNode& dst,
                              JsonNode& src,
                              const std::string& path,
                              std::string_view file)
{
  for (auto& [key, value] : src.members) {
    if (value.is_null()) {
      continue;  // null == absent: never overrides, never deletes
    }
    const auto sub = join_path(path, key);
    auto* cur = dst.find(key);
    if (cur != nullptr && !cur->is_null()
        && structure(cur->kind) != structure(value.kind))
    {
      const auto prev = m_field_files_.find(sub);
      issue(MergeIssue {
          .kind = MergeIssueKind::type_conflict,
          .path = sub,
          .first_file = prev != m_field_files_.end() ? prev->second : "",
          .second_file = std::string {file},
          .message = std::format("{}: a JSON {} in {} after a JSON {}",
                                 sub,
                                 kind_name(value.kind),
                                 file,
                                 kind_name(cur->kind)),
      });
      continue;
    }
    if (cur == nullptr) {
      dst.members.emplace_back(key, JsonNode {});
      cur = &dst.members.back().second;
      cur->kind = value.kind;
    } else if (cur->is_null()) {
      cur->kind = value.kind;
    }
    if (value.is_object()) {
      merge_object(*cur, value, sub, file);
      m_field_files_.try_emplace(sub, std::string {file});
    } else if (value.is_array() && is_uid_array_key(key)) {
      merge_array(*cur, value, sub, key, file);
      m_field_files_.try_emplace(sub, std::string {file});
    } else {
      *cur = std::move(value);
      m_field_files_.insert_or_assign(sub, std::string {file});
    }
  }
}

void CaseMerger::merge_array(JsonNode& dst,
                             JsonNode& src,
                             const std::string& path,
                             std::string_view key,
                             std::string_view file)
{
  const bool annotation =
      std::ranges::contains(m_options_.annotation_arrays, key);
  auto& state = m_arrays_[path];
  for (auto& e : src.items) {
    const auto* uid_node = annotation ? nullptr : e.find("uid");
    if (uid_node == nullptr || uid_node->is_null()) {
      dst.items.push_back(std::move(e));  // annotation / uid-less: verbatim
      continue;
    }
    auto uid = jcs::write(*uid_node);
    auto canon = jcs::write(e, canonical_options);
    if (const auto it = state.uids.find(uid); it != state.uids.end()) {
      if (it->second.canonical != canon) {
        issue(MergeIssue {
            .kind = MergeIssueKind::uid_conflict,
            .path = path,
            .uid = uid,
            .first_file = it->second.file,
            .second_file = std::string {file},
            .message = std::format(
                "{}/uid {} is defined in {} and again, different, in {}",
                path,
                uid,
                it->second.file,
                file),
        });
      }
      continue;  // identical repeat: the same element
    }
    std::string name;
    if (const auto* n = e.find("name"); n != nullptr && n->is_string()) {
      name = n->text;
      // Across files only: inside one file a repeated name is the
      // typed validator's call (block names repeat per stage).
      if (const auto it = state.names.find(name); it != state.names.end()
          && it->second.first != uid && it->second.second != file)
      {
        issue(MergeIssue {
            .kind = MergeIssueKind::name_conflict,
            .path = path,
            .uid = uid,
            .name = name,
            .first_file = it->second.second,
            .second_file = std::string {file},
            .message =
                std::format("{}: name '{}' has uid {} in {} and uid {} in {}",
                            path,
                            name,
                            it->second.first,
                            it->second.second,
                            uid,
                            file),
        });
        continue;
      }
      state.names.try_emplace(name, uid, std::string {file});
    }
    state.uids.try_emplace(uid,
                           Seen {
                               .canonical = std::move(canon),
                               .file = std::string {file},
                           });
    dst.items.push_back(std::move(e));
    m_elements_.push_back(MergeOrigin {
        .path = path,
        .uid = std::move(uid),
        .file = std::string {file},
    });
  }
}

std::string CaseMerger::merged_text() const
{
  return jcs::write(m_merged_, output_options);
}

std::string CaseMerger::report_json() const
{
  const auto str = [](const std::string& s)
  { return JsonNode::make_string(s); };
  JsonNode elements = JsonNode::make_array();
  for (const auto& e : m_elements_) {
    JsonNode o = JsonNode::make_object();
    o.members.emplace_back("path", str(e.path));
    o.members.emplace_back("uid", str(e.uid));
    o.members.emplace_back("file", str(e.file));
    elements.items.push_back(std::move(o));
  }
  JsonNode issues = JsonNode::make_array();
  for (const auto& i : m_issues_) {
    JsonNode o = JsonNode::make_object();
    o.members.emplace_back(
        "kind", JsonNode::make_string(std::string {to_string(i.kind)}));
    o.members.emplace_back("path", str(i.path));
    o.members.emplace_back("uid", str(i.uid));
    o.members.emplace_back("name", str(i.name));
    o.members.emplace_back("first_file", str(i.first_file));
    o.members.emplace_back("second_file", str(i.second_file));
    o.members.emplace_back("message", str(i.message));
    issues.items.push_back(std::move(o));
  }
  JsonNode root = JsonNode::make_object();
  root.members.emplace_back("ok", JsonNode::make_bool(ok()));
  root.members.emplace_back("merged", m_merged_);
  root.members.emplace_back("issues", std::move(issues));
  root.members.emplace_back("elements", std::move(elements));
  return jcs::write(root, output_options);
}

std::expected<CaseMerger, std::string> merge_case_files(
    std::span<const std::filesystem::path> files,
    MergeByUidOptions options,
    const std::optional<std::uint64_t> max_bytes)
{
  CaseMerger merger {std::move(options)};
  for (const auto& f : files) {
    auto text = read_text_file(resolve_json_file(f), max_bytes);
    if (!text) {
      return std::unexpected(std::move(text.error()));
    }
    // A malformed file is recorded as an issue; the merge goes on.
    std::ignore = merger.add_text(*text, f.string());
  }
  return merger;
}

}  // namespace gtopt
