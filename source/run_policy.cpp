/**
 * @file      run_policy.cpp
 * @brief     Signed run policy: trusted keys, policy format, enforcement
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/case_credential.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/policy_pubkeys.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/run_policy.hpp>
#include <gtopt/secure_file.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/std_compat.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

namespace
{

namespace fs = std::filesystem;

constexpr std::size_t max_key_file_bytes = 64UZ * 1024;
constexpr std::size_t max_signature_bytes = 64UZ * 1024;
constexpr std::size_t max_policy_bytes = 64UZ * 1024 * 1024;

[[nodiscard]] std::string json_quote(std::string_view s)
{
  return std::format("\"{}\"", json_escape_string(s));
}

/// A symlink_status result that means "does not exist" (ENOENT only: a
/// non-directory in the middle of the path stays an error).
[[nodiscard]] bool missing(const fs::file_status& st,
                           const std::error_code& ec) noexcept
{
  return st.type() == fs::file_type::not_found
      && (!ec || ec == std::errc::no_such_file_or_directory);
}

/// Read a whole regular file of at most @p max_bytes.
[[nodiscard]] std::expected<std::string, std::string> read_small_file(
    const fs::path& path, std::size_t max_bytes)
{
  std::error_code ec;
  const auto size = fs::file_size(path, ec);
  if (ec) {
    return std::unexpected(
        std::format("cannot read {}: {}", path.string(), ec.message()));
  }
  if (size > max_bytes) {
    return std::unexpected(std::format("{} is too large ({} bytes, limit {})",
                                       path.string(),
                                       size,
                                       max_bytes));
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return std::unexpected(std::format("cannot open {}", path.string()));
  }
  std::string out(static_cast<std::size_t>(size), '\0');
  in.read(out.data(), static_cast<std::streamsize>(out.size()));
  if (!in && !in.eof()) {
    return std::unexpected(std::format("cannot read {}", path.string()));
  }
  out.resize(static_cast<std::size_t>(in.gcount()));
  return out;
}

[[nodiscard]] bool is_sha256_hex(std::string_view s) noexcept
{
  return s.size() == 64
      && std::ranges::all_of(
             s,
             [](char c)
             { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// `YYYY-MM-DDTHH:MM:SSZ` (digits checked; ranges are not).
[[nodiscard]] bool is_utc_timestamp(std::string_view s) noexcept
{
  constexpr std::string_view shape = "dddd-dd-ddTdd:dd:ddZ";
  if (s.size() != shape.size()) {
    return false;
  }
  return std::ranges::all_of(std::views::zip(s, shape),
                             [](const auto& cw)
                             {
                               const auto [c, want] = cw;
                               return want == 'd' ? (c >= '0' && c <= '9')
                                                  : c == want;
                             });
}

// ── Policy JSON parsing ────────────────────────────────────────────────

using JsonValue = daw::json::json_value;

struct ParseError : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

/// Iterate the members of a JSON object, rejecting duplicate names.
template<typename F>
void for_each_member(const JsonValue& obj, std::string_view where, const F& f)
{
  if (!obj.is_class()) {
    throw ParseError {std::format("{} must be a JSON object", where)};
  }
  std::set<std::string, std::less<>> seen;
  for (const auto& jp : obj) {
    if (!jp.name) {
      throw ParseError {std::format("{}: member without a name", where)};
    }
    const std::string name {*jp.name};
    if (!seen.insert(name).second) {
      throw ParseError {
          std::format("{}: duplicate member '{}'", where, name),
      };
    }
    f(name, jp.value);
  }
}

[[nodiscard]] std::string get_string(const JsonValue& v, std::string_view what)
{
  if (!v.is_string()) {
    throw ParseError {std::format("{} must be a string", what)};
  }
  return v.as<std::string>();
}

[[nodiscard]] bool get_bool(const JsonValue& v, std::string_view what)
{
  if (!v.is_bool()) {
    throw ParseError {std::format("{} must be true or false", what)};
  }
  return v.as<bool>();
}

[[nodiscard]] double get_number(const JsonValue& v, std::string_view what)
{
  if (!v.is_number()) {
    throw ParseError {std::format("{} must be a number", what)};
  }
  const auto d = v.as<double>();
  if (!std::isfinite(d)) {
    throw ParseError {std::format("{} must be finite", what)};
  }
  return d;
}

[[nodiscard]] std::uint64_t get_count(const JsonValue& v, std::string_view what)
{
  const auto d = get_number(v, what);
  if (d < 0 || d != std::floor(d) || d > 9.0e15) {
    throw ParseError {
        std::format("{} must be a non-negative integer", what),
    };
  }
  return static_cast<std::uint64_t>(d);
}

[[nodiscard]] std::vector<std::string> get_string_list(const JsonValue& v,
                                                       std::string_view what,
                                                       bool sha256)
{
  if (!v.is_array()) {
    throw ParseError {std::format("{} must be an array of strings", what)};
  }
  std::vector<std::string> out;
  for (const auto& item : v) {
    auto s = get_string(item.value, std::format("{} item", what));
    if (sha256) {
      std::ranges::transform(s,
                             s.begin(),
                             [](unsigned char c)
                             { return static_cast<char>(std::tolower(c)); });
      if (!is_sha256_hex(s)) {
        throw ParseError {
            std::format("{}: '{}' is not a SHA-256 hex digest", what, s),
        };
      }
    }
    out.push_back(std::move(s));
  }
  return out;
}

void parse_integrity(const JsonValue& v, RunPolicy& p)
{
  for_each_member(
      v,
      "integrity",
      [&](const std::string& name, const JsonValue& m)
      {
        if (name == "min_fingerprint_level") {
          const auto level = get_count(m, "integrity.min_fingerprint_level");
          if (level > 3) {
            throw ParseError {"integrity.min_fingerprint_level must be 0..3"};
          }
          p.min_fingerprint_level = static_cast<int>(level);
        } else if (name == "deterministic") {
          p.require_deterministic = get_bool(m, "integrity.deterministic");
        } else if (name == "min_input_verify") {
          auto mode = get_string(m, "integrity.min_input_verify");
          if (input_verify_rank(mode) < 0) {
            throw ParseError {
                "integrity.min_input_verify must be \"off\", \"warn\" or "
                "\"strict\"",
            };
          }
          p.min_input_verify = std::move(mode);
        } else {
          throw ParseError {std::format("unknown member integrity.{}", name)};
        }
      });
}

/// `case_signing_keys`: minisign public key lines (base64 of `Ed` | key
/// id | key, the line of a `.pub` file); one key per item, at least one.
[[nodiscard]] std::vector<MinisignPublicKey> get_key_list(const JsonValue& v)
{
  constexpr std::string_view what = "case_signing_keys";
  if (!v.is_array()) {
    throw ParseError {
        std::format("{} must be an array of minisign public keys", what),
    };
  }
  std::vector<MinisignPublicKey> out;
  for (const auto& item : v) {
    const auto line = get_string(item.value, std::format("{} item", what));
    if (line.contains('\n') || line.contains("untrusted comment")) {
      throw ParseError {
          std::format("{}: give the key line of the .pub file only (the "
                      "base64 line, without the comment)",
                      what),
      };
    }
    auto keys = parse_minisign_public_keys(line);
    if (!keys || keys->size() != 1) {
      throw ParseError {
          std::format("{}: '{}' is not a minisign public key ({})",
                      what,
                      line,
                      keys ? std::string {"several keys"} : keys.error()),
      };
    }
    out.push_back(keys->front());
  }
  if (out.empty()) {
    throw ParseError {
        std::format("{} must list at least one key (omit the member for no "
                    "rule)",
                    what),
    };
  }
  return out;
}

void parse_limits(const JsonValue& v, RunPolicy& p)
{
  for_each_member(
      v,
      "limits",
      [&](const std::string& name, const JsonValue& m)
      {
        if (name == "max_input_files") {
          p.max_input_files = get_count(m, "limits.max_input_files");
        } else if (name == "max_input_bytes") {
          const auto bytes = get_number(m, "limits.max_input_bytes");
          if (bytes < 0) {
            throw ParseError {"limits.max_input_bytes must be >= 0"};
          }
          p.max_input_bytes = bytes;
        } else {
          throw ParseError {std::format("unknown member limits.{}", name)};
        }
      });
}

void parse_options(const JsonValue& v, RunPolicy& p)
{
  for_each_member(
      v,
      "options",
      [&](const std::string& name, const JsonValue& m)
      {
        const auto what = std::format("options.{}", name);
        if (name.empty()) {
          throw ParseError {"options: empty key"};
        }
        if (m.is_bool()) {
          p.options.emplace_back(name, PolicyScalar {m.as<bool>()});
        } else if (m.is_number()) {
          p.options.emplace_back(name, PolicyScalar {get_number(m, what)});
        } else if (m.is_string()) {
          p.options.emplace_back(name, PolicyScalar {m.as<std::string>()});
        } else {
          throw ParseError {
              std::format("{} must be a string, number or boolean", what),
          };
        }
      });
}

[[nodiscard]] RunPolicy parse_policy_document(std::string_view json)
{
  constexpr std::string_view ws = " \t\r\n";
  const auto first = json.find_first_not_of(ws);
  if (first == std::string_view::npos) {
    throw ParseError {"empty document"};
  }
  json.remove_prefix(first);
  const JsonValue doc {daw::string_view {json.data(), json.size()}};
  // One JSON value and nothing after it (as Python's json.loads requires).
  if (doc.is_class()) {
    const auto raw = doc.get_string_view();
    const auto used =
        static_cast<std::size_t>(raw.data() + raw.size() - json.data());
    if (json.substr(std::min(used, json.size())).find_first_not_of(ws)
        != std::string_view::npos)
    {
      throw ParseError {"trailing data after the JSON object"};
    }
  }
  RunPolicy p;
  bool have_format = false;
  bool have_version = false;
  bool have_id = false;
  for_each_member(
      doc,
      "policy",
      [&](const std::string& name, const JsonValue& m)
      {
        if (name == "format") {
          if (get_string(m, "format") != RunPolicy::format_name) {
            throw ParseError {
                std::format("format must be \"{}\"", RunPolicy::format_name),
            };
          }
          have_format = true;
        } else if (name == "version") {
          if (get_count(m, "version")
              != static_cast<std::uint64_t>(RunPolicy::format_version))
          {
            throw ParseError {
                std::format("unsupported policy version (this gtopt reads "
                            "version {})",
                            RunPolicy::format_version),
            };
          }
          have_version = true;
        } else if (name == "policy_id") {
          p.policy_id = get_string(m, "policy_id");
          have_id = !p.policy_id.empty();
        } else if (name == "description") {
          p.description = get_string(m, "description");
        } else if (name == "expires_at") {
          auto s = get_string(m, "expires_at");
          if (!is_utc_timestamp(s)) {
            throw ParseError {"expires_at must be YYYY-MM-DDTHH:MM:SSZ"};
          }
          p.expires_at = std::move(s);
        } else if (name == "integrity") {
          parse_integrity(m, p);
        } else if (name == "solvers") {
          p.solvers = get_string_list(m, "solvers", /*sha256=*/false);
        } else if (name == "plugin_sha256") {
          p.plugin_sha256 =
              get_string_list(m, "plugin_sha256", /*sha256=*/true);
        } else if (name == "binary_sha256") {
          p.binary_sha256 =
              get_string_list(m, "binary_sha256", /*sha256=*/true);
        } else if (name == "input_sha256") {
          p.input_sha256 = get_string_list(m, "input_sha256", /*sha256=*/true);
        } else if (name == "model_input_hash") {
          p.model_input_hash =
              get_string_list(m, "model_input_hash", /*sha256=*/true);
        } else if (name == "options") {
          parse_options(m, p);
        } else if (name == "limits") {
          parse_limits(m, p);
        } else if (name == "allow_test_hooks") {
          p.allow_test_hooks = get_bool(m, "allow_test_hooks");
        } else if (name == "case_signing_keys") {
          p.case_signing_keys = get_key_list(m);
        } else {
          throw ParseError {std::format("unknown member '{}'", name)};
        }
      });
  if (!have_format || !have_version || !have_id) {
    throw ParseError {
        "format, version and a non-empty policy_id are required",
    };
  }
  return p;
}

// ── Evaluation helpers ─────────────────────────────────────────────────

[[nodiscard]] std::string scalar_to_string(const PolicyScalar& v)
{
  return std::visit(
      []<typename T>(const T& x) -> std::string
      {
        if constexpr (std::is_same_v<T, bool>) {
          return x ? "true" : "false";
        } else if constexpr (std::is_same_v<T, double>) {
          return std::format("{}", x);
        } else {
          return json_quote(x);
        }
      },
      v);
}

/// Compare a pinned option with the resolved options JSON; empty = equal.
[[nodiscard]] std::string option_mismatch(const JsonValue& options,
                                          const std::string& key,
                                          const PolicyScalar& want)
{
  const auto got = options.find_member(daw::string_view {key});
  if (!got || got.is_null()) {
    return std::format("options.{}: is unset, policy requires {}",
                       key,
                       scalar_to_string(want));
  }
  const auto actual = got.get_string_view();
  const bool equal = std::visit(
      [&]<typename T>(const T& x) -> bool
      {
        if constexpr (std::is_same_v<T, bool>) {
          return got.is_bool() && got.as<bool>() == x;
        } else if constexpr (std::is_same_v<T, double>) {
          return got.is_number() && got.as<double>() == x;
        } else {
          return got.is_string() && got.as<std::string>() == x;
        }
      },
      want);
  if (equal) {
    return {};
  }
  return std::format("options.{}: is {}, policy requires {}",
                     key,
                     got.is_string() ? json_quote(got.as<std::string>())
                                     : std::string {actual},
                     scalar_to_string(want));
}

[[nodiscard]] bool listed(const std::vector<std::string>& allowed,
                          std::string_view value)
{
  return std::ranges::contains(allowed, value);
}

/// The `case_signing_keys` rule: every case credential of the run is
/// signed by a pinned key (and verified by the case trust directory).
void case_key_violations(const RunPolicy& policy,
                         const PolicyRunState& state,
                         std::vector<std::string>& out)
{
  constexpr std::string_view need =
      "run policy requires a case credential signed by a pinned key";
  if (state.input_verify && *state.input_verify == "off") {
    out.push_back(std::format(
        "case_signing_keys: input_verify=off does not check the case "
        "credential; {}",
        need));
    return;
  }
  if (!state.case_credentials) {
    return;
  }
  for (const auto& c : *state.case_credentials) {
    if (c.signature == "no-credential") {
      out.push_back(std::format(
          "case_signing_keys: no case credential ({}); {}", c.path, need));
    } else if (c.signature != "verified") {
      out.push_back(
          std::format("case_signing_keys: case credential {} is {}{}; {}",
                      c.path,
                      c.signature,
                      c.key_id.empty() ? std::string {}
                                       : std::format(" (key {})", c.key_id),
                      need));
    } else if (std::ranges::none_of(
                   policy.case_signing_keys,
                   [&](const MinisignPublicKey& k)
                   { return k.base64() == c.signer_public_key; }))
    {
      out.push_back(std::format(
          "case_signing_keys: case credential {} is signed by key {}, which "
          "the run policy does not pin (a key trusted by case_trust_dir is "
          "not enough)",
          c.path,
          c.key_id));
    }
  }
}

}  // namespace

// ── Trusted keys ──────────────────────────────────────────────────────

std::expected<std::optional<std::string>, std::string> read_protected_key_file(
    const fs::path& path, unsigned owner_uid)
{
  const auto dir =
      path.parent_path().empty() ? fs::path {"."} : path.parent_path();

  // Type checks: std::filesystem::symlink_status (portable lstat).  A
  // missing file or directory is not an error (no key there).
  std::error_code ec;
  const auto dst = fs::symlink_status(dir, ec);
  if (missing(dst, ec)) {
    return std::nullopt;
  }
  if (ec) {
    return std::unexpected(
        std::format("cannot stat {}: {}", dir.string(), ec.message()));
  }
  if (fs::is_symlink(dst)) {
    return std::unexpected(
        std::format("{} is a symlink (refused)", dir.string()));
  }
  if (!fs::is_directory(dst)) {
    return std::unexpected(std::format("{} is not a directory", dir.string()));
  }

  // Owner / permission checks: POSIX only; Windows has ACLs instead (the
  // skip is logged once).
  if (!owner_checks_supported()) {
    warn_owner_check_skipped("Trusted key files");
  }
  const auto dinfo = path_info_nofollow(dir);
  if (!dinfo) {
    return std::unexpected(dinfo.error());
  }
  if (dinfo->owner) {
    if (const auto why = owner_problem(*dinfo->owner, owner_uid); !why.empty())
    {
      return std::unexpected(
          std::format("directory {}: {}", dir.string(), why));
    }
  }

  const auto lst = fs::symlink_status(path, ec);
  if (missing(lst, ec)) {
    return std::nullopt;
  }
  if (ec) {
    return std::unexpected(
        std::format("cannot stat {}: {}", path.string(), ec.message()));
  }
  if (fs::is_symlink(lst)) {
    return std::unexpected(
        std::format("{} is a symlink (refused)", path.string()));
  }
  if (!fs::is_regular_file(lst)) {
    return std::unexpected(
        std::format("{} is not a regular file", path.string()));
  }

  const auto finfo = path_info_nofollow(path);
  if (!finfo) {
    return std::unexpected(finfo.error());
  }
  if (finfo->owner) {
    if (const auto why = owner_problem(*finfo->owner, owner_uid); !why.empty())
    {
      return std::unexpected(std::format("{}: {}", path.string(), why));
    }
  }

  // Open without following a symlink (O_NOFOLLOW / reparse points refused);
  // the opened file must be the one checked above (same identity) and is
  // re-checked through the handle.
  auto read = read_file_nofollow(path, max_key_file_bytes);
  if (!read) {
    return std::unexpected(read.error());
  }
  if (finfo->identity && *finfo->identity != read->identity) {
    return std::unexpected(
        std::format("{} changed while it was opened (refused)", path.string()));
  }
  if (read->owner) {
    if (const auto why = owner_problem(*read->owner, owner_uid); !why.empty()) {
      return std::unexpected(std::format("{}: {}", path.string(), why));
    }
  }
  return std::optional<std::string> {std::move(read->content)};
}

std::expected<TrustedPolicyKeys, std::string> load_trusted_policy_keys(
    std::string_view builtin,
    const fs::path& system_path,
    unsigned system_owner_uid,
    const char* test_override)
{
  if (test_override != nullptr && *test_override != '\0') {
    auto text = read_small_file(test_override, max_key_file_bytes);
    if (!text) {
      return std::unexpected(std::format("test policy key: {}", text.error()));
    }
    auto keys = parse_minisign_public_keys(*text);
    if (!keys) {
      return std::unexpected(
          std::format("test policy key {}: {}", test_override, keys.error()));
    }
    return TrustedPolicyKeys {
        .keys = std::move(*keys),
        .source = std::format("test-hook:{}", test_override),
    };
  }

  auto system = read_protected_key_file(system_path, system_owner_uid);
  if (!system) {
    return std::unexpected(
        std::format("insecure trusted policy key file: {}", system.error()));
  }
  if (*system) {
    auto keys = parse_minisign_public_keys(**system);
    if (!keys) {
      return std::unexpected(
          std::format("{}: {}", system_path.string(), keys.error()));
    }
    return TrustedPolicyKeys {
        .keys = std::move(*keys),
        .source = system_path.string(),
    };
  }

  std::string lines {builtin};
  std::ranges::replace(lines, ' ', '\n');
  if (lines.find_first_not_of(" \t\r\n") == std::string::npos) {
    return std::unexpected(std::format(
        "no trusted policy key: this gtopt was built without one "
        "(-DGTOPT_POLICY_PUBKEY_FILE=approver.pub) and {} does not exist",
        system_path.string()));
  }
  auto keys = parse_minisign_public_keys(lines);
  if (!keys) {
    return std::unexpected(
        std::format("compiled-in policy key: {}", keys.error()));
  }
  return TrustedPolicyKeys {
      .keys = std::move(*keys),
      .source = "compiled-in",
  };
}

std::expected<TrustedPolicyKeys, std::string> load_trusted_policy_keys()
{
  const char* test_override = nullptr;
  if constexpr (test_hooks_enabled()) {
    test_override = std::getenv(std::string {test_policy_key_env}.c_str());
  }
  return load_trusted_policy_keys(k_builtin_policy_pubkeys,
                                  fs::path {system_policy_key_path},
                                  /*system_owner_uid=*/0,
                                  test_override);
}

// ── Policy document ───────────────────────────────────────────────────

std::expected<RunPolicy, std::string> parse_run_policy(std::string_view json)
{
  try {
    return parse_policy_document(json);
  } catch (const ParseError& e) {
    return std::unexpected(std::format("invalid policy: {}", e.what()));
  } catch (const daw::json::json_exception& e) {
    return std::unexpected(
        std::format("invalid policy: malformed JSON ({})", e.reason()));
  } catch (const std::exception& e) {
    return std::unexpected(std::format("invalid policy: {}", e.what()));
  }
}

std::vector<std::string> evaluate_run_policy(const RunPolicy& policy,
                                             const PolicyRunState& state)
{
  std::vector<std::string> out;

  if (policy.expires_at && !state.now_utc.empty()
      && state.now_utc > *policy.expires_at)
  {
    out.push_back(std::format("expires_at: the policy expired at {}",
                              *policy.expires_at));
  }

  if (!policy.allow_test_hooks && !state.test_hook_vars.empty()) {
    std::string names;
    for (const auto& n : state.test_hook_vars) {
      names += names.empty() ? n : ", " + n;
    }
    out.push_back(
        std::format("allow_test_hooks: test hooks are set ({})", names));
  }

  if (policy.min_fingerprint_level && state.fingerprint_level
      && *state.fingerprint_level < *policy.min_fingerprint_level)
  {
    out.push_back(std::format(
        "integrity.min_fingerprint_level: the run uses level {}, the "
        "policy requires >= {} (set integrity_options.fingerprint_level)",
        *state.fingerprint_level,
        *policy.min_fingerprint_level));
  }
  if (policy.require_deterministic && state.deterministic
      && !*state.deterministic)
  {
    out.emplace_back(
        "integrity.deterministic: the policy requires --deterministic");
  }

  if (policy.min_input_verify && state.input_verify
      && input_verify_rank(*state.input_verify)
          < input_verify_rank(*policy.min_input_verify))
  {
    out.push_back(std::format(
        "integrity.min_input_verify: run policy requires input_verify={}{}, "
        "got {} (set integrity_options.input_verify or --input-verify)",
        *policy.min_input_verify,
        *policy.min_input_verify == "strict" ? "" : " or stricter",
        *state.input_verify));
  }
  if (!policy.case_signing_keys.empty()) {
    case_key_violations(policy, state, out);
  }

  if (!policy.solvers.empty() && state.solver
      && !listed(policy.solvers, *state.solver))
  {
    out.push_back(
        std::format("solvers: solver '{}' is not allowed", *state.solver));
  }

  if (!policy.binary_sha256.empty() && state.binary_sha256
      && !listed(policy.binary_sha256, *state.binary_sha256))
  {
    out.push_back(
        std::format("binary_sha256: the gtopt binary ({}) is not allowed",
                    state.binary_sha256->empty() ? std::string {"unhashed"}
                                                 : *state.binary_sha256));
  }

  if (!policy.model_input_hash.empty() && state.model_input_hash
      && !listed(policy.model_input_hash, *state.model_input_hash))
  {
    out.push_back(std::format(
        "model_input_hash: the merged model (gtopt_state.json, {}) is not "
        "the approved one",
        state.model_input_hash->empty() ? std::string {"not written"}
                                        : *state.model_input_hash));
  }

  std::uint64_t n_inputs = 0;
  double input_bytes = 0;
  for (const auto& e : state.entries) {
    if (e.process_scope) {
      if (e.role == manifest_role::solver_plugin
          && !policy.plugin_sha256.empty()
          && !listed(policy.plugin_sha256, e.sha256))
      {
        out.push_back(
            std::format("plugin_sha256: solver plugin {} ({}) is not allowed",
                        e.abs_path,
                        e.sha256.empty() ? "unhashed" : e.sha256));
      }
      continue;
    }
    ++n_inputs;
    input_bytes += static_cast<double>(e.size);
    if (!policy.input_sha256.empty() && !listed(policy.input_sha256, e.sha256))
    {
      out.push_back(std::format("input_sha256: {} {} ({}) is not approved",
                                e.role,
                                e.abs_path,
                                e.sha256.empty() ? "unhashed" : e.sha256));
    }
  }
  if (policy.max_input_files && n_inputs > *policy.max_input_files) {
    out.push_back(std::format("limits.max_input_files: {} files read, limit {}",
                              n_inputs,
                              *policy.max_input_files));
  }
  if (policy.max_input_bytes && input_bytes > *policy.max_input_bytes) {
    out.push_back(std::format("limits.max_input_bytes: {} bytes read, limit {}",
                              input_bytes,
                              *policy.max_input_bytes));
  }

  if (!policy.options.empty() && state.options_json) {
    try {
      const JsonValue options {daw::string_view {*state.options_json}};
      for (const auto& [key, want] : policy.options) {
        if (auto why = option_mismatch(options, key, want); !why.empty()) {
          out.push_back(std::move(why));
        }
      }
    } catch (const daw::json::json_exception& e) {
      out.push_back(
          std::format("options: cannot read the run options ({})", e.reason()));
    }
  }
  return out;
}

std::vector<std::string> active_test_hook_vars()
{
  std::vector<std::string> out;
  if constexpr (!test_hooks_enabled()) {
    return out;
  }
  for (auto& [name, value] : gtopt_environment(spawn_environment())) {
    if (name.starts_with("GTOPT_TEST_") && name != test_policy_key_env) {
      out.push_back(std::move(name));
    }
  }
  return out;
}

std::string policy_utc_now()
{
  const auto now = std::chrono::floor<std::chrono::seconds>(
      std::chrono::system_clock::now());
  return std::format("{:%FT%TZ}", now);
}

namespace
{
struct SelfExeDigest
{
  std::mutex mutex;
  std::optional<std::string> real;
  std::optional<std::string> override_digest;
  int computations {0};
};

SelfExeDigest& self_exe_digest() noexcept
{
  static SelfExeDigest digest;
  return digest;
}
}  // namespace

std::string self_exe_sha256()
{
  auto& d = self_exe_digest();
  const std::scoped_lock lock(d.mutex);
  if (d.override_digest) {
    return *d.override_digest;
  }
  if (!d.real) {
    ++d.computations;
    d.real = sha256_file_hex(platform::running_image_path())
                 .value_or(std::string {});
  }
  return *d.real;
}

int self_exe_sha256_computations() noexcept
{
  auto& d = self_exe_digest();
  const std::scoped_lock lock(d.mutex);
  return d.computations;
}

void set_self_exe_sha256_for_testing(std::optional<std::string> digest)
{
  auto& d = self_exe_digest();
  const std::scoped_lock lock(d.mutex);
  d.override_digest = std::move(digest);
}

std::optional<std::vector<PolicyCaseCredential>> policy_case_credentials()
{
  const auto& guard = case_cred::CaseCredentialGuard::instance();
  if (!guard.active()) {
    return std::nullopt;
  }
  std::vector<PolicyCaseCredential> out;
  for (const auto& r : guard.reports()) {
    out.push_back(PolicyCaseCredential {
        .path = r.path.string(),
        .signature = std::string {r.signature_state()},
        .key_id = r.key_id,
        .signer_public_key = r.signer_public_key,
    });
  }
  return out;
}

PolicyRunState policy_state_from_manifest()
{
  auto& manifest = RunManifest::instance();
  manifest.complete_hashes();
  PolicyRunState state {
      .now_utc = policy_utc_now(),
      .entries = manifest.entries(),
      .test_hook_vars = active_test_hook_vars(),
  };
  if (const auto policy = PolicyGuard::instance().policy();
      policy && !policy->case_signing_keys.empty())
  {
    state.case_credentials = policy_case_credentials();
  }
  // Only the binary_sha256 rule reads the binary hash: hashing a large
  // executable (GBs under coverage) at every stage for nothing was the
  // single most expensive step of a policy-checked run.
  if (const auto policy = PolicyGuard::instance().policy();
      policy && !policy->binary_sha256.empty())
  {
    state.binary_sha256 = self_exe_sha256();
  }
  return state;
}

// ── PolicyGuard ───────────────────────────────────────────────────────

PolicyGuard& PolicyGuard::instance()
{
  static PolicyGuard guard;
  return guard;
}

void PolicyGuard::reset()
{
  const std::scoped_lock lock(m_mutex_);
  m_policy_.reset();
  m_policy_path_.clear();
  m_policy_sha256_.clear();
  m_signature_path_.clear();
  m_signature_sha256_.clear();
  m_verified_ = {};
  m_key_source_.clear();
  m_stages_.clear();
  m_violations_.clear();
  RunManifest::instance().set_policy_json({});
}

std::expected<void, std::string> PolicyGuard::activate(
    const fs::path& policy_file,
    const fs::path& signature_file,
    const TrustedPolicyKeys& keys)
{
  const auto sig_path = signature_file.empty()
      ? fs::path {policy_file.string() + ".minisig"}
      : signature_file;

  // Read once: the bytes that are verified are the bytes that are parsed.
  auto text = read_small_file(policy_file, max_policy_bytes);
  if (!text) {
    return std::unexpected(std::format("policy: {}", text.error()));
  }
  auto sig_text = read_small_file(sig_path, max_signature_bytes);
  if (!sig_text) {
    return std::unexpected(
        std::format("policy signature: {}", sig_text.error()));
  }
  auto sig = parse_minisign_signature(*sig_text);
  if (!sig) {
    return std::unexpected(
        std::format("policy signature {}: {}", sig_path.string(), sig.error()));
  }
  auto verified = verify_minisign(*text, *sig, keys.keys);
  if (!verified) {
    return std::unexpected(std::format("policy {} REJECTED: {} (keys: {})",
                                       policy_file.string(),
                                       verified.error(),
                                       keys.source));
  }
  auto policy = parse_run_policy(*text);
  if (!policy) {
    return std::unexpected(
        std::format("policy {}: {}", policy_file.string(), policy.error()));
  }

  std::error_code ec;
  const auto abs = [&ec](const fs::path& p)
  { return fs::absolute(p, ec).lexically_normal().string(); };

  const std::scoped_lock lock(m_mutex_);
  m_policy_ = std::move(*policy);
  m_policy_path_ = abs(policy_file);
  m_policy_sha256_ = sha256_hex(*text);
  m_signature_path_ = abs(sig_path);
  m_signature_sha256_ = sha256_hex(*sig_text);
  m_verified_ = std::move(*verified);
  m_key_source_ = keys.source;
  m_stages_.clear();
  m_violations_.clear();
  spdlog::info(
      "  policy '{}' verified: signed by key {} ({}), sha256 {}, trusted "
      "comment: {}",
      m_policy_->policy_id,
      m_verified_.key_id,
      m_key_source_,
      m_policy_sha256_,
      m_verified_.trusted_comment);
  publish_unlocked();
  return {};
}

bool PolicyGuard::active() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_policy_.has_value();
}

bool PolicyGuard::violated() const
{
  const std::scoped_lock lock(m_mutex_);
  return !m_violations_.empty();
}

std::optional<RunPolicy> PolicyGuard::policy() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_policy_;
}

std::expected<void, std::string> PolicyGuard::check(std::string_view stage,
                                                    const PolicyRunState& state)
{
  const std::scoped_lock lock(m_mutex_);
  if (!m_policy_) {
    return {};
  }
  m_stages_.emplace_back(stage);
  for (auto& v : evaluate_run_policy(*m_policy_, state)) {
    if (!std::ranges::contains(m_violations_, v)) {
      spdlog::error(
          "policy '{}' violated ({}): {}", m_policy_->policy_id, stage, v);
      m_violations_.push_back(std::move(v));
    }
  }
  publish_unlocked();
  if (m_violations_.empty()) {
    return {};
  }
  return std::unexpected(
      std::format("run violates policy '{}' ({} violation(s); first: {})",
                  m_policy_->policy_id,
                  m_violations_.size(),
                  m_violations_.front()));
}

std::expected<void, std::string> PolicyGuard::check_plugin(const fs::path& path)
{
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_policy_ || m_policy_->plugin_sha256.empty()) {
      return {};
    }
  }
  // Hash the (possibly large) plugin file WITHOUT the guard's mutex: every
  // other policy query would otherwise wait for the whole read.
  const auto digest = sha256_file_hex(path).value_or(std::string {});
  const std::scoped_lock lock(m_mutex_);
  if (!m_policy_ || m_policy_->plugin_sha256.empty()) {
    return {};  // the policy was cleared meanwhile
  }
  if (listed(m_policy_->plugin_sha256, digest)) {
    return {};
  }
  auto msg = std::format("plugin_sha256: solver plugin {} ({}) is not allowed",
                         path.string(),
                         digest.empty() ? "unreadable" : digest);
  if (!std::ranges::contains(m_violations_, msg)) {
    spdlog::error("policy '{}' violated: {}", m_policy_->policy_id, msg);
    m_violations_.push_back(msg);
  }
  publish_unlocked();
  return std::unexpected(std::move(msg));
}

std::string PolicyGuard::manifest_json() const
{
  const std::scoped_lock lock(m_mutex_);
  return manifest_json_unlocked();
}

std::string PolicyGuard::manifest_json_unlocked() const
{
  if (!m_policy_) {
    return {};
  }
  const auto list = [](const std::vector<std::string>& v)
  {
    std::string s = "[";
    for (const auto& [i, x] : gtopt::compat::enumerate(v)) {
      s += std::format("{}{}", i == 0 ? "" : ", ", json_quote(x));
    }
    return s + "]";
  };
  return std::format(
      "{{\"policy_id\": {}, \"file\": {}, \"sha256\": {}, "
      "\"signature_file\": {}, \"signature_sha256\": {}, \"key_id\": {}, "
      "\"key_source\": {}, \"algorithm\": {}, \"trusted_comment\": {}, "
      "\"verified\": true, \"test_hooks_compiled\": {}, \"result\": {}, "
      "\"checked\": {}, \"violations\": {}}}",
      json_quote(m_policy_->policy_id),
      json_quote(m_policy_path_),
      json_quote(m_policy_sha256_),
      json_quote(m_signature_path_),
      json_quote(m_signature_sha256_),
      json_quote(m_verified_.key_id),
      json_quote(m_key_source_),
      json_quote(m_verified_.algorithm),
      json_quote(m_verified_.trusted_comment),
      test_hooks_enabled() ? "true" : "false",
      json_quote(m_violations_.empty() ? "pass" : "violated"),
      list(m_stages_),
      list(m_violations_));
}

void PolicyGuard::publish_unlocked() const
{
  RunManifest::instance().set_policy_json(manifest_json_unlocked());
}

}  // namespace gtopt
