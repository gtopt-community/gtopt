/**
 * @file      run_manifest.cpp
 * @brief     Per-run input manifest (`gtopt_manifest.json`) and audit block
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/atomic_file.hpp>
#include <gtopt/build_info.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/option_class.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/std_compat.hpp>
#include <unistd.h>

namespace daw::json
{
template<>
struct json_data_contract<gtopt::NetworkFingerprintEntry>
{
  using type =
      json_member_list<json_number<"scene_uid", int>,
                       json_number<"phase_uid", int>,
                       json_number<"stage_uid", int>,
                       json_string<"network", std::string>,
                       json_number<"buses", std::size_t>,
                       json_number<"ac_lines", std::size_t>,
                       json_number<"dc_lines", std::size_t>,
                       json_number<"zero_impedance_branches", std::size_t>,
                       json_string<"zero_impedance_mode", std::string>>;

  [[nodiscard]] static auto to_json_data(
      const gtopt::NetworkFingerprintEntry& e)
  {
    return std::forward_as_tuple(e.scene_uid,
                                 e.phase_uid,
                                 e.stage_uid,
                                 e.network,
                                 e.buses,
                                 e.ac_lines,
                                 e.dc_lines,
                                 e.zero_impedance_branches,
                                 e.zero_impedance_mode);
  }
};
}  // namespace daw::json

namespace gtopt
{

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string utc_now_iso()
{
  const auto now = std::chrono::floor<std::chrono::seconds>(
      std::chrono::system_clock::now());
  return std::format("{:%FT%TZ}", now);
}

[[nodiscard]] std::string random_id()
{
  std::random_device rd;
  std::string out;
  out.reserve(32);
  for (int i = 0; i < 4; ++i) {
    std::format_to(std::back_inserter(out), "{:08x}", rd());
  }
  return out;
}

[[nodiscard]] std::string absolute_normal(const fs::path& path)
{
  std::error_code ec;
  const auto abs = fs::absolute(path, ec);
  return (ec ? path : abs).lexically_normal().string();
}

/// One warning per repaired string, at most 20 per process (argv and
/// environment values are written on every manifest update).
void warn_utf8_repaired_text(std::string_view repaired)
{
  static std::atomic<int> left {20};
  if (left.fetch_sub(1, std::memory_order_relaxed) > 0) {
    constexpr std::size_t max_shown = 80;
    SPDLOG_WARN("JSON output: invalid UTF-8 replaced by U+FFFD in '{}'",
                printable_for_diagnostic(
                    repaired.substr(0, std::min(repaired.size(), max_shown))));
  }
}

[[nodiscard]] std::string json_quote(std::string_view s)
{
  return std::format("\"{}\"", json_escape_string(s));
}

void append_entry(std::string& out,
                  const ManifestEntry& e,
                  std::string_view indent)
{
  out += std::format(
      "{0}{{\"role\": {1}, \"path\": {2}, \"abs_path\": {3}, "
      "\"variant\": {4}, \"size\": {5}, \"sha256\": {6}}}",
      indent,
      json_quote(e.role),
      json_quote(e.path),
      json_quote(e.abs_path),
      json_quote(e.variant),
      e.size,
      json_quote(e.sha256));
}

}  // namespace

std::string json_escape_string(std::string_view s)
{
  // Writers repair, loaders reject: a path, argv or
  // environment value, or a name read from Parquet, may hold bytes that
  // are not UTF-8; the JSON written stays valid UTF-8.
  std::string repaired;
  if (find_invalid_utf8(s)) {
    repaired = repaired_utf8(s);
    warn_utf8_repaired_text(repaired);
    s = repaired;
  }
  std::string out;
  out.reserve(s.size() + 2);
  for (const char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20U) {
          std::format_to(std::back_inserter(out),
                         "\\u{:04x}",
                         static_cast<unsigned>(static_cast<unsigned char>(c)));
        } else {
          out += c;
        }
    }
  }
  return out;
}

RunManifest& RunManifest::instance()
{
  static RunManifest manifest;
  return manifest;
}

void RunManifest::stage_cli(std::vector<std::string> argv,
                            const fs::path& config_file)
{
  const std::scoped_lock lock(m_mutex_);
  m_staged_argv_ = std::move(argv);
  m_staged_config_ =
      config_file.empty() ? std::string {} : config_file.string();
}

void RunManifest::begin_run()
{
  std::string config;
  {
    const std::scoped_lock lock(m_mutex_);
    m_enabled_.store(false, std::memory_order_release);
    std::erase_if(m_entries_,
                  [](const auto& kv) { return !kv.second.process_scope; });
    m_manifest_id_ = random_id();
    m_parent_manifest_id_.clear();
    m_started_at_ = utc_now_iso();
    m_argv_ = std::exchange(m_staged_argv_, {});
    config = std::exchange(m_staged_config_, {});
    std::error_code ec;
    m_cwd_ = fs::current_path(ec).string();
    m_model_input_path_.clear();
    m_model_input_hash_.clear();
    m_options_json_.clear();
    m_model_signature_.clear();
    m_result_signature_.clear();
    m_config_signature_.clear();
    m_solver_name_.clear();
    m_solver_version_.clear();
    m_fingerprints_.clear();
    m_network_fingerprints_.clear();
    m_policy_json_.clear();
    m_case_credential_id_.clear();
    m_case_credential_json_.clear();
    m_output_partition_.clear();
    // Failures / partial files recorded before this run (an earlier run
    // in the same process) are not this run's.
    m_output_failures_base_ = output_write_failures().size();
    m_partial_outputs_base_ = partial_outputs().size();
  }
  cuts::CutLineage::instance().reset();
  if (!config.empty()) {
    record_input(manifest_role::config_file, config);
  }
}

void RunManifest::enable()
{
  if (enable_inputs()) {
    record_binary();
  }
}

bool RunManifest::enable_inputs()
{
  if (m_enabled_.exchange(true, std::memory_order_acq_rel)) {
    return false;
  }
  hash_pending();
  return true;
}

void RunManifest::record_binary()
{
  const auto exe = platform::executable_path();
  if (!exe.empty()) {
    record_process_input(manifest_role::binary, exe);
  }
}

void RunManifest::record(std::string_view role,
                         const fs::path& path,
                         std::string_view variant,
                         bool process_scope)
{
  if (path.empty()) {
    return;
  }
  const auto abs = absolute_normal(path);
  std::string key;
  key.reserve(role.size() + 1 + abs.size());
  key.append(role).push_back('\0');
  key += abs;

  bool do_hash = false;
  {
    const std::scoped_lock lock(m_mutex_);
    if (m_entries_.contains(key)) {
      return;
    }
    std::error_code ec;
    const auto size = fs::file_size(abs, ec);
    m_entries_.emplace(key,
                       ManifestEntry {
                           .role = std::string {role},
                           .path = path.string(),
                           .abs_path = abs,
                           .variant = std::string {variant},
                           .size = ec ? 0 : size,
                           .sha256 = {},
                           .process_scope = process_scope,
                       });
    do_hash = m_enabled_.load(std::memory_order_acquire);
  }
  if (!do_hash) {
    return;
  }
  auto digest = sha256_file_hex(abs).value_or(std::string {});
  const std::scoped_lock lock(m_mutex_);
  if (const auto it = m_entries_.find(key); it != m_entries_.end()) {
    it->second.sha256 = std::move(digest);
  }
}

void RunManifest::record_input(std::string_view role,
                               const fs::path& path,
                               std::string_view variant)
{
  record(role, path, variant, /*process_scope=*/false);
}

void RunManifest::record_process_input(std::string_view role,
                                       const fs::path& path,
                                       std::string_view variant)
{
  record(role, path, variant, /*process_scope=*/true);
}

void RunManifest::hash_pending()
{
  std::vector<std::pair<std::string, std::string>> todo;  // key, abs_path
  {
    const std::scoped_lock lock(m_mutex_);
    for (const auto& [key, e] : m_entries_) {
      if (e.sha256.empty()) {
        todo.emplace_back(key, e.abs_path);
      }
    }
  }
  for (const auto& [key, abs] : todo) {
    auto digest = sha256_file_hex(abs).value_or(std::string {});
    const std::scoped_lock lock(m_mutex_);
    if (const auto it = m_entries_.find(key); it != m_entries_.end()) {
      it->second.sha256 = std::move(digest);
    }
  }
}

void RunManifest::set_model_input(const fs::path& state_json)
{
  auto digest = sha256_file_hex(state_json).value_or(std::string {});
  const std::scoped_lock lock(m_mutex_);
  m_model_input_path_ = absolute_normal(state_json);
  m_model_input_hash_ = std::move(digest);
}

void RunManifest::set_parent_manifest_id(std::string id)
{
  const std::scoped_lock lock(m_mutex_);
  m_parent_manifest_id_ = std::move(id);
}

namespace
{

[[nodiscard]] bool in_keep_set(OptionClass cls,
                               std::span<const OptionClass> keep) noexcept
{
  return std::ranges::find(keep, cls) != keep.end();
}

/// Copy of the `PlanningOptions` JSON object keeping only the members of
/// the requested classes (mixed groups are filtered leaf by leaf).
[[nodiscard]] jcs::JsonNode filter_options_node(
    const jcs::JsonNode& root, std::span<const OptionClass> keep)
{
  auto out = jcs::JsonNode::make_object();
  out.members.reserve(root.members.size());
  for (const auto& [key, value] : root.members) {
    const auto cls = option_class_for_path(key);
    if (!cls) {
      continue;
    }
    if (value.is_object()) {
      auto sub = jcs::JsonNode::make_object();
      sub.members.reserve(value.members.size());
      for (const auto& [leaf, leaf_value] : value.members) {
        std::string sub_path;
        sub_path.reserve(key.size() + 1 + leaf.size());
        sub_path.append(key);
        sub_path.push_back('.');
        sub_path.append(leaf);
        const auto leaf_cls = option_class_for_path(sub_path);
        if (leaf_cls && in_keep_set(*leaf_cls, keep)) {
          sub.members.push_back({.first = leaf, .second = leaf_value});
        }
      }
      // A group is kept when one of its leaves is: the leaf class decides
      // (an override may put a leaf in a class its group's default is not).
      if (!sub.members.empty()) {
        out.members.push_back({.first = key, .second = std::move(sub)});
      }
    } else if (in_keep_set(*cls, keep)) {
      out.members.push_back({.first = key, .second = value});
    }
  }
  return out;
}

}  // namespace

void RunManifest::set_options_json(std::string json)
{
  std::string model_sig;
  std::string result_sig;
  std::string config_sig;
  if (const auto parsed = jcs::parse(json); parsed && parsed->is_object()) {
    std::string defaults_sha;
    if (const auto defaults = try_builtin_defaults(); defaults) {
      defaults_sha = defaults->sha256();
    }
    constexpr std::array model_keep {OptionClass::model};
    constexpr std::array result_keep {
        OptionClass::model,
        OptionClass::numerical,
    };
    model_sig =
        sha256_hex(jcs::write(filter_options_node(*parsed, model_keep)));
    result_sig =
        sha256_hex(defaults_sha + "\n"
                   + jcs::write(filter_options_node(*parsed, result_keep)));
    config_sig = sha256_hex(defaults_sha + "\n" + jcs::write(*parsed));
  } else {
    const auto fallback = sha256_hex(json);
    model_sig = fallback;
    result_sig = fallback;
    config_sig = fallback;
  }

  const std::scoped_lock lock(m_mutex_);
  m_options_json_ = std::move(json);
  m_model_signature_ = std::move(model_sig);
  m_result_signature_ = std::move(result_sig);
  m_config_signature_ = std::move(config_sig);
}

void RunManifest::set_solver(std::string name, std::string version)
{
  const std::scoped_lock lock(m_mutex_);
  m_solver_name_ = std::move(name);
  m_solver_version_ = std::move(version);
}

void RunManifest::set_fingerprint(int scene_uid,
                                  int phase_uid,
                                  std::string json_object)
{
  const std::scoped_lock lock(m_mutex_);
  m_fingerprints_[{scene_uid, phase_uid}] = std::move(json_object);
}

void RunManifest::set_network_fingerprint(NetworkFingerprintEntry entry)
{
  const std::scoped_lock lock(m_mutex_);
  const int key = entry.stage_uid;
  m_network_fingerprints_[key] = std::move(entry);
}

std::vector<NetworkFingerprintEntry> RunManifest::network_fingerprints() const
{
  const std::scoped_lock lock(m_mutex_);
  std::vector<NetworkFingerprintEntry> out;
  out.reserve(m_network_fingerprints_.size());
  for (const auto& e : m_network_fingerprints_ | std::views::values) {
    out.push_back(e);
  }
  return out;
}

void RunManifest::set_policy_json(std::string json_object)
{
  const std::scoped_lock lock(m_mutex_);
  m_policy_json_ = std::move(json_object);
}

void RunManifest::set_case_credential(std::string id, std::string json_object)
{
  const std::scoped_lock lock(m_mutex_);
  m_case_credential_id_ = std::move(id);
  m_case_credential_json_ = std::move(json_object);
}

void RunManifest::set_output_partition(std::string partition)
{
  const std::scoped_lock lock(m_mutex_);
  m_output_partition_ = std::move(partition);
}

std::string RunManifest::case_credential_id() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_case_credential_id_;
}

std::map<std::pair<int, int>, std::string> RunManifest::fingerprints() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_fingerprints_;
}

void RunManifest::complete_hashes()
{
  if (enabled()) {
    hash_pending();
  }
}

std::string RunManifest::manifest_id() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_manifest_id_;
}

std::string RunManifest::options_sha256() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_options_json_.empty() ? std::string {} : sha256_hex(m_options_json_);
}

std::string RunManifest::model_signature() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_model_signature_;
}

std::string RunManifest::result_signature() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_result_signature_;
}

std::string RunManifest::config_signature() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_config_signature_;
}

std::string RunManifest::model_input_hash() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_model_input_hash_;
}

std::vector<ManifestEntry> RunManifest::entries() const
{
  const std::scoped_lock lock(m_mutex_);
  std::vector<ManifestEntry> out;
  out.reserve(m_entries_.size());
  for (const auto& e : m_entries_ | std::views::values) {
    out.push_back(e);
  }
  return out;
}

std::string RunManifest::inputs_digest() const
{
  // The map is ordered by role + '\0' + abs_path, which is the canonical
  // order the Python verifier reproduces.
  Sha256 h;
  const std::scoped_lock lock(m_mutex_);
  for (const auto& e : m_entries_ | std::views::values) {
    if (e.process_scope) {
      continue;
    }
    h.update(e.role);
    h.update(std::string_view {"\0", 1});
    h.update(e.abs_path);
    h.update(std::string_view {"\0", 1});
    h.update(e.sha256);
    h.update("\n");
  }
  return h.hex_digest();
}

std::optional<RunAuditRef> RunManifest::audit_ref() const
{
  if (!enabled()) {
    return std::nullopt;
  }
  const std::scoped_lock lock(m_mutex_);
  return RunAuditRef {
      .manifest_id = m_manifest_id_,
      .manifest_file = std::string {file_name},
      .model_input_hash = m_model_input_hash_,
  };
}

std::string RunManifest::to_json(std::string_view status) const
{
  const auto digest = inputs_digest();
  const auto build = build_info();
  const auto env = gtopt_environment(spawn_environment());

  const std::scoped_lock lock(m_mutex_);
  std::string out;
  out.reserve(4096 + (m_entries_.size() * 256) + m_options_json_.size());
  out += "{\n";
  out += "  \"format\": \"gtopt-run-manifest\",\n";
  out += std::format("  \"version\": {},\n", format_version);
  out += std::format("  \"manifest_id\": {},\n", json_quote(m_manifest_id_));
  if (!m_parent_manifest_id_.empty()) {
    out += std::format("  \"parent_manifest_id\": {},\n",
                       json_quote(m_parent_manifest_id_));
  }
  out += std::format("  \"status\": {},\n", json_quote(status));
  out += std::format("  \"started_at\": {},\n", json_quote(m_started_at_));
  out += std::format("  \"written_at\": {},\n", json_quote(utc_now_iso()));
  out += std::format(
      "  \"gtopt\": {{\"version\": {}, \"revision\": {}, \"build_tag\": "
      "{}}},\n",
      json_quote(build.version),
      json_quote(build.git_revision),
      json_quote(build.build_tag));
  // The built-in option defaults the run resolved its unset options
  // against: path, SHA-256 and schema version tie a result to
  // the exact defaults file.
  if (const auto& defaults = try_builtin_defaults(); defaults) {
    out += std::format(
        "  \"defaults\": {{\"path\": {}, \"sha256\": {}, "
        "\"schema_version\": {}, \"source\": {}, \"hash_verified\": {}}},\n",
        json_quote(absolute_normal(defaults->path())),
        json_quote(defaults->sha256()),
        defaults->schema_version(),
        json_quote(defaults_source_name(defaults->source())),
        defaults->hash_verified() ? "true" : "false");
  }
  out += std::format("  \"pid\": {},\n", static_cast<std::int64_t>(::getpid()));
  out += std::format("  \"cwd\": {},\n", json_quote(m_cwd_));

  out += "  \"argv\": [";
  for (const auto& [i, a] : gtopt::compat::enumerate(m_argv_)) {
    out += std::format("{}{}", i == 0 ? "" : ", ", json_quote(a));
  }
  out += "],\n";

  out += "  \"environment\": {";
  for (const auto& [i, kv] : gtopt::compat::enumerate(env)) {
    out += std::format("{}{}: {}",
                       i == 0 ? "" : ", ",
                       json_quote(kv.first),
                       json_quote(kv.second));
  }
  out += "},\n";

  out += std::format("  \"solver\": {{\"name\": {}, \"version\": {}}},\n",
                     json_quote(m_solver_name_),
                     json_quote(m_solver_version_));
  out += std::format("  \"model_input\": {{\"path\": {}, \"sha256\": {}}},\n",
                     json_quote(m_model_input_path_),
                     json_quote(m_model_input_hash_));
  out += std::format("  \"model_input_hash\": {},\n",
                     json_quote(m_model_input_hash_));
  out += std::format("  \"inputs_digest\": {},\n", json_quote(digest));
  if (!m_options_json_.empty()) {
    out += std::format("  \"options_sha256\": {},\n",
                       json_quote(sha256_hex(m_options_json_)));
    out += std::format("  \"model_signature\": {},\n",
                       json_quote(m_model_signature_));
    out += std::format("  \"result_signature\": {},\n",
                       json_quote(m_result_signature_));
    out += std::format("  \"config_signature\": {},\n",
                       json_quote(m_config_signature_));
    out += "  \"options\": ";
    out += m_options_json_;
    out += ",\n";
  }

  if (const auto cut_audit = cuts::CutLineage::instance().audit_json();
      cut_audit != "[]")
  {
    out += "  \"cut_audit\": ";
    out += cut_audit;
    out += ",\n";
  }

  if (!m_case_credential_json_.empty()) {
    out += std::format("  \"case_credential_id\": {},\n",
                       json_quote(m_case_credential_id_));
    out += "  \"case_credential\": ";
    out += m_case_credential_json_;
    out += ",\n";
  }

  // How the result streams ended up on disk: the
  // layout actually written (per_scene may fall back to per_phase), the
  // writes that failed, and the files kept partial under a staging name.
  if (!m_output_partition_.empty()) {
    out += std::format("  \"output_partition_effective\": {},\n",
                       json_quote(m_output_partition_));
  }
  const auto since = [](std::vector<std::string> all, std::size_t base)
  {
    all.erase(
        all.begin(),
        all.begin() + static_cast<std::ptrdiff_t>(std::min(base, all.size())));
    return all;
  };
  if (const auto failures =
          since(output_write_failures(), m_output_failures_base_);
      !failures.empty())
  {
    out += std::format("  \"output_failures\": {},\n",
                       to_json_text(failures, "run manifest"));
  }
  if (const auto partial = since(partial_outputs(), m_partial_outputs_base_);
      !partial.empty())
  {
    out += std::format("  \"output_partial_files\": {},\n",
                       to_json_text(partial, "run manifest"));
  }

  if (!m_policy_json_.empty()) {
    out += "  \"policy\": ";
    out += m_policy_json_;
    out += ",\n";
  }

  if (!m_network_fingerprints_.empty()) {
    std::vector<NetworkFingerprintEntry> nets;
    for (const auto& e : m_network_fingerprints_ | std::views::values) {
      nets.push_back(e);
    }
    out += std::format("  \"network_fingerprints\": {},\n",
                       daw::json::to_json_array(nets));
  }

  if (!m_fingerprints_.empty()) {
    out += "  \"fingerprints\": [\n";
    for (bool first = true; const auto& [key, obj] : m_fingerprints_) {
      out += std::format(
          "{}    {{\"scene_uid\": {}, \"phase_uid\": {}, "
          "\"hashes\": {}}}",
          first ? "" : ",\n",
          key.first,
          key.second,
          obj);
      first = false;
    }
    out += "\n  ],\n";
  }

  const auto write_list = [&](std::string_view name, bool process_scope)
  {
    out += std::format("  \"{}\": [\n", name);
    bool first = true;
    for (const auto& e : m_entries_ | std::views::values) {
      if (e.process_scope != process_scope) {
        continue;
      }
      if (!first) {
        out += ",\n";
      }
      append_entry(out, e, "    ");
      first = false;
    }
    out += "\n  ]";
  };
  write_list("inputs", false);
  out += ",\n";
  write_list("process_inputs", true);
  out += "\n}\n";
  return out;
}

fs::path RunManifest::write(const fs::path& output_dir, std::string_view status)
{
  if (!enabled()) {
    return {};
  }
  // Entries recorded while the hash of a concurrent reader was still in
  // flight are complete by now; anything still unhashed is retried.
  hash_pending();

  auto path = output_dir / file_name;
  // Shared atomic writer: unique temporary, confined by the path sandbox
  // (mode 0640 with one), fsync, rename; creates output_dir.
  if (auto written = write_file_atomic(path, to_json(status)); !written) {
    SPDLOG_WARN("manifest: {}", written.error());
    return {};
  }
  return path;
}

std::string active_manifest_id()
{
  const auto& m = RunManifest::instance();
  return m.enabled() ? m.manifest_id() : std::string {};
}

}  // namespace gtopt
