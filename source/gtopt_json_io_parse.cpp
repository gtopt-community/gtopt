/**
 * @file      gtopt_json_io_parse.cpp
 * @brief     JSON parsing of Planning files (split from gtopt_json_io.cpp)
 * @date      2026-04-09
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Contains parse_planning_files() — instantiates from_json<Planning> with
 * StrictParsePolicy, which rejects unknown JSON fields (exact mapping).
 */

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <deque>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/compressed_text_file.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_foreign_sections.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json_canonicalize.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/merge_by_uid.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sealed_file.hpp>
#include <gtopt/system_arrays.hpp>
#include <gtopt/utf8_names.hpp>
#include <sodium.h>
#include <spdlog/stopwatch.h>

namespace gtopt
{

namespace
{

/// The existing file for the JSON name @p p: @p p itself, or the first
/// existing of its variants `x.json`, `x.json.gz`, `x.json.zst` (plain
/// wins, a warning names the ignored ones; `resolve_json_file`).
[[nodiscard]] std::optional<std::filesystem::path> existing_json_variant(
    const std::filesystem::path& p)
{
  auto resolved = resolve_json_file(p);
  if (std::filesystem::exists(resolved)) {
    return resolved;
  }
  return std::nullopt;
}

/// Map a planning-file argument to the JSON path that is actually read:
/// force the `.json` extension (a name already ending in `.json`,
/// `.json.gz` or `.json.zst` is kept), take the first existing of
/// `x.json`, the sealed `x.json.gtseal`, `x.json.gz`, `x.json.zst` and,
/// when none is found relative to the CWD, fall back to
/// `<input_directory>/<filename>` (same variants).  The returned path may
/// not exist — callers check before reading it.
[[nodiscard]] std::filesystem::path locate_planning_file(
    const std::string& planning_file,
    const std::optional<std::string>& input_directory,
    bool verbose)
{
  std::filesystem::path fpath(planning_file);
  // A sealed planning file is named explicitly (`delta.json.gtseal`) or
  // found next to a missing plaintext one (`-s delta` -> delta.json.gtseal).
  if (fpath.extension() == seal::file_suffix) {
    if (!std::filesystem::exists(fpath) && input_directory.has_value()) {
      auto alt =
          std::filesystem::path(input_directory.value()) / fpath.filename();
      if (std::filesystem::exists(alt)) {
        fpath = std::move(alt);
      }
    }
    return fpath;
  }
  // `case.json.zst` / `case.json.gz` named explicitly are read as given.
  if (!text_file_stem(fpath, ".json")) {
    fpath.replace_extension(".json");
  }
  const auto sealed_twin = [](const std::filesystem::path& p)
  {
    auto s = p;
    s += seal::file_suffix;
    return s;
  };
  if (!std::filesystem::exists(fpath) && fpath.extension() == ".json"
      && std::filesystem::exists(sealed_twin(fpath)))
  {
    return sealed_twin(fpath);
  }
  if (auto found = existing_json_variant(fpath)) {
    return *found;
  }

  if (input_directory.has_value()) {
    const auto alt =
        std::filesystem::path(input_directory.value()) / fpath.filename();
    if (auto found = existing_json_variant(alt)) {
      if (verbose) {
        SPDLOG_INFO("  Found '{}' in input_directory '{}'",
                    found->filename().string(),
                    input_directory.value());
      }
      return *found;
    }
  }
  return fpath;
}

/// Render a `daw::json::json_exception` with the line / column and the
/// up-to-50 characters that precede the error position in `document`.
///
/// Replaces `daw::json::to_formatted_string`, which (daw_json_link
/// v3.31) starts its context window at
/// `parse_location - min(50, distance(doc, parse_location + 1))`, i.e.
/// ONE BYTE BEFORE the document whenever the error lies in its first 50
/// characters (e.g. `{ this is not valid JSON }`).  That out-of-bounds
/// read was reported by ThreadSanitizer as a heap-use-after-free and by
/// valgrind as "1 bytes before a block".  Here every access stays inside
/// `document`, and a parse location outside it (a pointer into some
/// other buffer) is never dereferenced.
[[nodiscard]] std::string format_json_error(
    const daw::json::json_exception& jex, std::string_view document)
{
  std::string result = "reason: " + jex.reason();
  const char* const loc = jex.parse_location();
  const char* const first = document.data();
  const char* const last = first + document.size();
  const std::less<const char*> before {};
  if (loc == nullptr || first == nullptr || before(loc, first)
      || before(last, loc))
  {
    return result;
  }
  const auto offset = static_cast<std::size_t>(loc - first);
  const auto head = document.substr(0, offset);
  const auto line_no = 1 + std::ranges::count(head, '\n');
  const auto last_nl = head.rfind('\n');
  const auto col_no =
      offset - (last_nl == std::string_view::npos ? 0 : last_nl + 1) + 1;
  constexpr std::size_t max_context = 50;
  // Whole UTF-8 characters only: the 50-byte window may start inside a
  // multibyte character ("Concepción"), and the byte at the error offset
  // may be the lead byte of one.
  const auto ctx_begin = std::min(
      offset,
      utf8_ceil(document, offset > max_context ? offset - max_context : 0));
  const auto ctx_end =
      utf8_ceil(document, std::min(offset + 1, document.size()));
  std::string context;
  context.reserve(ctx_end - ctx_begin);
  for (const char c : document.substr(ctx_begin, ctx_end - ctx_begin)) {
    if (c != '\n' && c != '\r') {
      context.push_back(c);
    }
  }
  // Under a path sandbox the file may belong to another tenant: report the
  // position only, never its bytes.
  if (path_sandbox_active()) {
    result +=
        std::format(" \nlocation: near line: {} col: {}", line_no, col_no);
    return result;
  }
  result += std::format(
      " \nlocation: near line: {} col: {}\n\"{}\"", line_no, col_no, context);
  return result;
}

/// Decrypt a sealed planning file in memory and parse it.  Errors never
/// echo the document (no context snippet, as under a path sandbox).
[[nodiscard]] std::expected<Planning, std::string> parse_sealed_planning_file(
    const std::filesystem::path& fpath, std::string_view enforce_dialect)
{
  auto name = fpath.filename();
  name.replace_extension();  // drop .gtseal
  const auto role = std::format("planning:{}", name.string());
  auto plain = ConfidentialMode::instance().open_sealed(
      fpath,
      role,
      manifest_role::planning_json,
      "json",
      std::numeric_limits<std::size_t>::max() / 2);
  if (!plain) {
    return std::unexpected(std::move(plain.error()));
  }
  SPDLOG_INFO("  Parsing sealed input file {}", fpath.string());
  if (auto err = validate_json_utf8((*plain)->view(), /*redact=*/true)) {
    return std::unexpected(std::format(
        "Invalid JSON in sealed file '{}' {}", fpath.string(), *err));
  }
  auto canonical = canonicalize_json_keys((*plain)->view(), enforce_dialect);
  const auto wipe = [&canonical]
  { ::sodium_memzero(canonical.data(), canonical.size()); };
  if (auto err = validate_json_input(
          canonical, JsonStrictRoot::planning, /*redact=*/true))
  {
    wipe();
    return std::unexpected(std::format(
        "Invalid JSON in sealed file '{}' {}", fpath.string(), *err));
  }
  (void)blank_foreign_sections(canonical, fpath.string());
  try {
    auto plan = daw::json::from_json<Planning>(json_document(canonical),
                                               StrictParsePolicy);
    wipe();
    return plan;
  } catch (const daw::json::json_exception& jex) {
    wipe();
    return std::unexpected(
        std::format("JSON parsing error in sealed file '{}': reason: {}",
                    fpath.string(),
                    jex.reason()));
  }
}

/// `--merge-rule by-uid`: the origin of each element of the merged
/// System, from the merger's (array path, uid, file) records.  Elements
/// without a uid have no record and stay without origin.
void record_merged_origins(System& sys,
                           const std::vector<MergeOrigin>& elements)
{
  constexpr std::string_view prefix {"system."};
  std::map<std::pair<std::string, Uid>, std::string> by_uid;
  for (const auto& e : elements) {
    if (!e.path.starts_with(prefix)) {
      continue;
    }
    Uid uid {unknown_uid};
    const char* const first = e.uid.data();
    const char* const last = first + e.uid.size();
    const auto [ptr, ec] = std::from_chars(first, last, uid);
    if (ec != std::errc {} || ptr != last) {
      continue;
    }
    by_uid.try_emplace(std::pair {e.path.substr(prefix.size()), uid}, e.file);
  }
  if (by_uid.empty()) {
    return;
  }
  for_each_system_array(
      sys,
      [&](std::string_view key, const auto& array)
      {
        for (const auto& element : array) {
          const auto [uid, name] = element_identity(element);
          if (uid == unknown_uid) {
            continue;
          }
          const auto it = by_uid.find(std::pair {std::string {key}, uid});
          if (it != by_uid.end()) {
            sys.element_origins.add(key, uid, name, it->second);
          }
        }
      });
}

/// A `gtopt_state.json` with an origin table: its elements get back the
/// case files they came from (instead of the snapshot's own name).
void restore_planning_origins(Planning& plan)
{
  if (plan.element_origins.has_value()) {
    restore_element_origins(plan.system, *plan.element_origins);
    plan.element_origins.reset();
  }
}

}  // namespace

std::expected<std::string, std::string> read_json_input_text(
    const std::filesystem::path& path,
    const std::optional<std::uint64_t> max_bytes)
{
  // Plain and compressed files go through the same capped reader: the
  // cap is the decompressed size of a `.gz` / `.zst` file and the size of
  // a plain one (#1214: a plain `system_file` / user-constraint
  // JSON used to bypass max_input_file_size).
  auto text = read_text_file(path, max_bytes);
  if (!text) {
    return std::unexpected(
        std::format("cannot read '{}': {}", path.string(), text.error()));
  }
  return std::move(*text);
}

Planning parse_planning_json(std::string_view json_content)
{
  // Rewrite alternative key names (PyPSA / pandapower / PLEXOS /
  // PSR SDDP / PLP / gtopt-modern) to their canonical gtopt form
  // before the strict daw::json parser sees the document.  See
  // include/gtopt/json_canonicalize.hpp and
  // docs/analysis/naming-conventions.md §9 / §10.
  // UTF-8 first, on the text as written (canonicalisation may shift
  // offsets): see validate_json_utf8.
  if (auto err = validate_json_utf8(json_content, path_sandbox_active())) {
    throw std::invalid_argument(
        std::format("<input>: invalid JSON input {}", *err));
  }
  auto canonical = canonicalize_json_keys(json_content);
  check_json_strict(canonical, JsonStrictRoot::planning, "<input>");
  (void)blank_foreign_sections(canonical, "<input>");
  return daw::json::from_json<Planning>(json_document(canonical),
                                        StrictParsePolicy);
}

std::optional<PlanningMergeRule> parse_planning_merge_rule(
    std::string_view name) noexcept
{
  if (name == "legacy") {
    return PlanningMergeRule::legacy;
  }
  if (name == "by-uid" || name == "by_uid") {
    return PlanningMergeRule::by_uid;
  }
  return std::nullopt;
}

std::expected<Planning, std::string> parse_planning_files(
    const std::vector<std::string>& planning_files,
    const std::optional<std::string>& input_directory,
    std::string_view enforce_dialect,
    PlanningMergeRule merge_rule,
    const std::vector<std::string>& set_options)
{
  const spdlog::stopwatch sw;
  // Read-time cap on the (decompressed) planning JSON files: the
  // --set resource_limits.max_input_file_size override when given, else
  // the finite decompression-bomb default (see resource_limits.hpp).
  const auto input_cap = planning_input_file_cap(set_options);
  Planning my_planning;
  const bool by_uid = merge_rule == PlanningMergeRule::by_uid;
  // by_uid: the plain files are merged as JSON (merge_by_uid.hpp) and
  // parsed once after the loop; sealed files are merged after them.
  CaseMerger merger;
  std::vector<std::filesystem::path> sealed_files;

  // The files to read, in merge order.  A file's `system.system_files`
  // fragments are read right after it (pushed at the front), as if they
  // followed it on the command line.
  struct PendingFile
  {
    std::string name;
    /// Directory of the file that named it (system_files), else empty.
    std::filesystem::path beside {};
  };
  std::deque<PendingFile> pending;
  for (const auto& f : planning_files) {
    pending.push_back(PendingFile {.name = f});
  }
  // Absolute paths already read (true: read as a system_files fragment).
  // A fragment named twice, or also given on the command line, would merge
  // its elements twice.  (A plain file repeated on the command line keeps
  // its historical behaviour.)
  std::map<std::filesystem::path, bool> read_paths;

  // The fragments @p plan names, queued right after @p fpath.
  const auto queue_system_files =
      [&](const Planning& plan, const std::filesystem::path& fpath)
  {
    const auto& names = plan.system.system_files;
    const auto dir = std::filesystem::absolute(fpath).parent_path();
    for (const auto& name : std::views::reverse(names)) {
      pending.push_front(PendingFile {.name = name, .beside = dir});
    }
  };

  while (!pending.empty()) {
    const auto item = std::move(pending.front());
    pending.pop_front();
    const auto& planning_file = item.name;
    try {
      auto fpath = std::filesystem::path {};
      if (!item.beside.empty()
          && std::filesystem::path {planning_file}.is_relative())
      {
        // a fragment is looked up next to the file that names it first
        fpath = locate_planning_file((item.beside / planning_file).string(),
                                     std::nullopt,
                                     /*verbose=*/false);
      }
      if (fpath.empty() || !std::filesystem::exists(fpath)) {
        fpath = locate_planning_file(
            planning_file, input_directory, /*verbose=*/true);
      }
      if (!std::filesystem::exists(fpath)) {
        if (!item.beside.empty()) {
          return std::unexpected(std::format(
              "system_files entry '{}' (named in a file of '{}') does not "
              "exist",
              planning_file,
              item.beside.string()));
        }
        return std::unexpected(
            std::format("Input file '{}' does not exist", fpath.string()));
      }
      const bool is_fragment = !item.beside.empty();
      const auto [seen, first_read] = read_paths.try_emplace(
          std::filesystem::weakly_canonical(fpath), is_fragment);
      if (!first_read && (is_fragment || seen->second)) {
        return std::unexpected(std::format(
            "planning file '{}' is read twice (named again{}): each file "
            "may enter the case once — drop the repeat from the command "
            "line or from system_files",
            fpath.string(),
            is_fragment ? " by a system_files list" : " on the command line"));
      }

      if (auto ok = sandbox_check(fpath, SandboxAccess::read); !ok) {
        return std::unexpected(ok.error());
      }
      if (fpath.extension() == seal::file_suffix) {
        if (by_uid) {
          // parsed after the merged plain files offered their decrypt key
          sealed_files.push_back(fpath);
          continue;
        }
        auto sealed = parse_sealed_planning_file(fpath, enforce_dialect);
        if (!sealed) {
          return std::unexpected(std::move(sealed.error()));
        }
        record_element_origins(sealed->system, fpath.filename().string());
        restore_planning_origins(*sealed);
        queue_system_files(*sealed, fpath);
        my_planning.merge(std::move(*sealed));
        continue;
      }
      const auto json_result = read_json_input_text(fpath, input_cap);

      if (!json_result) {
        return std::unexpected(std::format("Failed to read input file '{}': {}",
                                           planning_file,
                                           json_result.error()));
      }

      SPDLOG_INFO("  Parsing input file {}", fpath.string());
      record_input_file(manifest_role::planning_json, fpath);

      // `canonical` must outlive the catch block: `daw::json::json_exception`
      // carries raw pointers into the buffer it was parsed from, and
      // `format_json_error` walks back from the error position looking
      // for the surrounding line.  Passing a different buffer (the
      // pre-canonicalisation source) made daw's `to_formatted_string`
      // segfault when the canonicalisation shifted byte offsets — see the
      // `BAT_ALICANTO` reproducer on the `plp_2y` case (gtopt-cases).
      // UTF-8 first, on the file as written, so the byte offset is the
      // file's (canonicalisation may shift it): daw's writer over-reads a
      // string holding raw invalid UTF-8 (validate_json_utf8).
      if (auto err =
              validate_json_utf8(json_result.value(), path_sandbox_active()))
      {
        return std::unexpected(
            std::format("Invalid JSON in file '{}' {}", fpath.string(), *err));
      }
      auto canonical =
          canonicalize_json_keys(json_result.value(), enforce_dialect);
      if (auto err = validate_json_input(
              canonical, JsonStrictRoot::planning, path_sandbox_active()))
      {
        return std::unexpected(
            std::format("Invalid JSON in file '{}' {}", fpath.string(), *err));
      }
      // the top-level sections of other tools (gtopt-stability): one
      // closed allow-list, each skip logged
      (void)blank_foreign_sections(canonical, fpath.string());
      if (by_uid) {
        if (auto added = merger.add_text(canonical, fpath.string()); !added) {
          return std::unexpected(std::format(
              "Invalid JSON in file '{}': {}", fpath.string(), added.error()));
        }
        continue;
      }
      try {
        auto plan = daw::json::from_json<Planning>(json_document(canonical),
                                                   StrictParsePolicy);
        // Every element of this file remembers it (cascade level
        // exclude_files / only_files).
        record_element_origins(plan.system, fpath.filename().string());
        restore_planning_origins(plan);
        queue_system_files(plan, fpath);
        my_planning.merge(std::move(plan));
        // A plaintext planning file may name the decrypt key of the
        // sealed planning files listed after it (lowest precedence).
        ConfidentialMode::instance().offer_options(
            my_planning.options.integrity_options);
      } catch (const daw::json::json_exception& jex) {
        return std::unexpected(
            std::format("JSON parsing error in file '{}': {}",
                        fpath.string(),
                        format_json_error(jex, canonical)));
      }

    } catch (const std::invalid_argument& ex) {
      // An enum-valued option with an unknown name (`output_format:
      // "bogus"`): the enum's constructor throws, listing the valid
      // names.  An input error (exit code 2), not an internal one.
      return std::unexpected(std::format(
          "Invalid option value in file '{}': {}", planning_file, ex.what()));
    } catch (const std::exception& ex) {
      return std::unexpected(
          std::format("Unexpected error processing file '{}': {}",
                      planning_file,
                      ex.what()));
    }
  }

  if (by_uid) {
    if (!merger.ok()) {
      std::string msg = "planning files do not merge by uid:";
      for (const auto& i : merger.issues()) {
        msg += std::format("\n  [{}] {}", to_string(i.kind), i.message);
      }
      return std::unexpected(std::move(msg));
    }
    auto merged = merger.merged_text();
    try {
      // merged into a default Planning, as the legacy path does per file
      auto plan = daw::json::from_json<Planning>(json_document(merged),
                                                 StrictParsePolicy);
      record_merged_origins(plan.system, merger.elements());
      restore_planning_origins(plan);
      my_planning.merge(std::move(plan));
      ConfidentialMode::instance().offer_options(
          my_planning.options.integrity_options);
    } catch (const daw::json::json_exception& jex) {
      return std::unexpected(
          std::format("JSON parsing error in the merged planning files: {}",
                      format_json_error(jex, merged)));
    }
    for (const auto& fpath : sealed_files) {
      auto sealed = parse_sealed_planning_file(fpath, enforce_dialect);
      if (!sealed) {
        return std::unexpected(std::move(sealed.error()));
      }
      record_element_origins(sealed->system, fpath.filename().string());
      restore_planning_origins(*sealed);
      my_planning.merge(std::move(*sealed));
    }
    if (!my_planning.system.system_files.empty()) {
      return std::unexpected(std::format(
          "system.system_files ({}) is not supported with --merge-rule "
          "by-uid: list the fragment files on the command line instead",
          std::ranges::to<std::string>(std::views::join_with(
              my_planning.system.system_files, std::string_view {", "}))));
    }
  }

  // The fragments are merged: the case holds no pending `system_files`
  // (a re-serialised planning — planning.json, a level dump — must not
  // read them again on top of their merged elements).
  my_planning.system.system_files.clear();

  SPDLOG_INFO("  Parse all input files time {:.3f}s", sw.elapsed().count());
  return my_planning;
}

PlanningDirectoryPeek peek_planning_directories(
    const std::vector<std::string>& planning_files,
    const std::optional<std::string>& input_directory)
{
  PlanningDirectoryPeek peek;

  for (const auto& planning_file : planning_files) {
    try {
      const auto fpath = locate_planning_file(
          planning_file, input_directory, /*verbose=*/false);
      if (!std::filesystem::exists(fpath)) {
        continue;  // parse_planning_files reports the missing file later
      }
      if (!sandbox_check(fpath, SandboxAccess::read)) {
        continue;  // parse_planning_files reports the violation later
      }
      const auto json_result = read_json_input_text(fpath);
      if (!json_result) {
        continue;
      }
      // Canonicalise so aliased option keys resolve exactly as in the
      // full parse.  `json_value` is lazy: only the `options` member is
      // walked; the (possibly large) `system` / `simulation` payloads
      // are skipped without being deserialised.
      const auto canonical = canonicalize_json_keys(json_result.value());
      const JsonValue doc {daw::string_view {canonical}};
      const auto read_string =
          [&doc](std::string_view path) -> std::optional<std::string>
      {
        const auto member =
            doc.find_member(daw::string_view {path.data(), path.size()});
        if (!member || !member.is_string()) {
          return std::nullopt;
        }
        return member.as<std::string>();
      };
      // Later files override earlier ones, matching Planning::merge.
      if (auto v = read_string("options.output_directory")) {
        peek.output_directory = std::move(v);
      }
      if (auto v = read_string("options.log_directory")) {
        peek.log_directory = std::move(v);
      }
    } catch (const std::exception& ex) {
      // Best effort: a malformed file is reported by the full parse.
      SPDLOG_DEBUG("peek_planning_directories: skipping '{}': {}",
                   planning_file,
                   ex.what());
    }
  }

  return peek;
}

}  // namespace gtopt
