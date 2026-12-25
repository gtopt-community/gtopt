/**
 * @file      install_manifest.cpp
 * @brief     Verify the installed gtopt against its install manifest
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <gtopt/attestation.hpp>
#include <gtopt/defaults_file_hash.hpp>
#include <gtopt/install_manifest.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/minisign.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/trusted_key_file.hpp>
#include <gtopt/utils.hpp>

#if GTOPT_PLATFORM_POSIX
#  include <sys/stat.h>
#endif

namespace gtopt::install_manifest
{

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string j_str(const JsonValue& v)
{
  return v.is_string() ? v.as<std::string>() : std::string {};
}

template<typename F>
void members(const JsonValue& obj, const F& f)
{
  if (!obj.is_class()) {
    return;
  }
  for (const auto& jp : obj) {
    if (jp.name) {
      f(std::string_view {jp.name->data(), jp.name->size()}, jp.value);
    }
  }
}

/// The `gtopt-source` entry of `resolvedDependencies`: git commit
/// and dirty flag.  Other entries and a missing entry are ignored.
void parse_source(const JsonValue& deps, Manifest& m)
{
  if (!deps.is_array()) {
    return;
  }
  for (const auto& jp : deps) {
    std::string name;
    std::string commit;
    bool dirty = false;
    members(jp.value,
            [&](std::string_view k, const JsonValue& x)
            {
              if (k == "name") {
                name = j_str(x);
              } else if (k == "digest") {
                members(x,
                        [&](std::string_view d, const JsonValue& h)
                        {
                          if (d == "gitCommit") {
                            commit = j_str(h);
                          }
                        });
              } else if (k == "annotations") {
                members(x,
                        [&](std::string_view a, const JsonValue& b)
                        {
                          if (a == "git_dirty" && b.is_bool()) {
                            dirty = b.as<bool>();
                          }
                        });
              }
            });
    if (name == "gtopt-source") {
      m.source_commit = std::move(commit);
      m.source_dirty = dirty;
      return;
    }
  }
}

[[nodiscard]] bool is_sha256(std::string_view s) noexcept
{
  return s.size() == 64
      && std::ranges::all_of(
             s,
             [](char c)
             { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// `prefix_relpath` is the manifest directory -> install prefix relative
/// path (the standard layout is `<prefix>/share/gtopt/install-manifest.json`,
/// i.e. "../.."), so unlike sums_safe_path a ".." component is legal.
/// Same hardening spirit: relative only (an absolute value would hijack
/// the path join and point the verification anywhere), no backslash /
/// CR / LF, and the ".." climb is bounded so a manifest cannot wander
/// the filesystem with "../../../../../..".
[[nodiscard]] bool prefix_safe_path(std::string_view path) noexcept
{
  constexpr std::size_t max_climb = 8;
  if (path.empty() || path.front() == '/' || path.contains('\\')
      || path.contains('\n') || path.contains('\r'))
  {
    return false;
  }
  std::size_t climb = 0;
  for (const auto& part : std::views::split(path, '/')) {
    const std::string_view p {part.begin(), part.end()};
    if (p == ".." && ++climb > max_climb) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::optional<std::string> read_file(const fs::path& p)
{
  const std::ifstream in(p, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return std::move(ss).str();
}

[[nodiscard]] fs::path running_executable()
{
  return platform::executable_path();
}

[[nodiscard]] fs::path canonical_or_empty(const fs::path& p)
{
  std::error_code ec;
  const auto c = fs::weakly_canonical(p, ec);
  return ec ? fs::path {} : c;
}

}  // namespace

std::expected<Manifest, std::string> parse(std::string_view text)
{
  Manifest m;
  std::string type;
  std::string predicate_type_seen;
  std::string format;
  int version = 0;
  bool subject_seen = false;
  if (auto err = validate_json_syntax(text)) {
    return std::unexpected(std::format("invalid JSON {}", *err));
  }
  try {
    const JsonValue doc {daw::string_view {text.data(), text.size()}};
    if (!doc.is_class()) {
      return std::unexpected("not a JSON object");
    }
    members(
        doc,
        [&](std::string_view n, const JsonValue& v)
        {
          if (n == "_type") {
            type = j_str(v);
          } else if (n == "predicateType") {
            predicate_type_seen = j_str(v);
          } else if (n == "subject" && v.is_array()) {
            subject_seen = true;
            for (const auto& jp : v) {
              Subject s;
              members(jp.value,
                      [&](std::string_view k, const JsonValue& x)
                      {
                        if (k == "name") {
                          s.name = j_str(x);
                        } else if (k == "digest") {
                          members(x,
                                  [&](std::string_view d, const JsonValue& h)
                                  {
                                    if (d == "sha256") {
                                      s.sha256 = j_str(h);
                                    }
                                  });
                        }
                      });
              m.subjects.push_back(std::move(s));
            }
          } else if (n == "predicate") {
            members(
                v,
                [&](std::string_view p, const JsonValue& bd)
                {
                  if (p != "buildDefinition") {
                    return;
                  }
                  members(
                      bd,
                      [&](std::string_view k, const JsonValue& x)
                      {
                        if (k == "externalParameters") {
                          members(x,
                                  [&](std::string_view e, const JsonValue& y)
                                  {
                                    if (e == "version") {
                                      m.version = j_str(y);
                                    }
                                  });
                        } else if (k == "resolvedDependencies") {
                          parse_source(x, m);
                        } else if (k == "internalParameters") {
                          members(x,
                                  [&](std::string_view e, const JsonValue& y)
                                  {
                                    if (e == "format") {
                                      format = j_str(y);
                                    } else if (e == "format_version"
                                               && y.is_number()) {
                                      // -1 (unsupported) when not an
                                      // int: never UB on 1e300 / 1.5.
                                      version =
                                          checked_integral<int>(y.as<double>())
                                              .value_or(-1);
                                    } else if (e == "prefix_relpath") {
                                      m.prefix_relpath = j_str(y);
                                    } else if (e == "binary") {
                                      m.binary = j_str(y);
                                    }
                                  });
                        }
                      });
                });
          }
        });
  } catch (const daw::json::json_exception& e) {
    return std::unexpected(std::format("malformed JSON ({})", e.reason()));
  }
  if (type != attestation::statement_type) {
    return std::unexpected(std::format(
        "_type is '{}', expected '{}'", type, attestation::statement_type));
  }
  if (predicate_type_seen != predicate_type) {
    return std::unexpected(std::format("predicateType is '{}', expected '{}'",
                                       predicate_type_seen,
                                       predicate_type));
  }
  if (format != format_name || version != format_version) {
    return std::unexpected(std::format(
        "format '{}' version {} is not supported (expected '{}' version {}); "
        "a newer gtopt-case / gtopt may read it",
        format,
        version,
        format_name,
        format_version));
  }
  if (!subject_seen || m.subjects.empty()) {
    return std::unexpected("no subject");
  }
  std::set<std::string> names;
  for (const auto& s : m.subjects) {
    if (!attestation::sums_safe_path(s.name) || !is_sha256(s.sha256)) {
      return std::unexpected(
          std::format("malformed subject '{}' / '{}'", s.name, s.sha256));
    }
    if (!names.insert(s.name).second) {
      return std::unexpected(std::format("duplicate subject '{}'", s.name));
    }
  }
  if (m.binary.empty() || !names.contains(m.binary)) {
    return std::unexpected("internalParameters.binary is not a subject");
  }
  if (m.prefix_relpath.empty()) {
    return std::unexpected("internalParameters.prefix_relpath is missing");
  }
  if (!prefix_safe_path(m.prefix_relpath)) {
    return std::unexpected(std::format(
        "internalParameters.prefix_relpath '{}' is not a safe relative path",
        m.prefix_relpath));
  }
  return m;
}

SignatureCheck check_signature(const fs::path& manifest_path,
                               std::string_view text,
                               const fs::path& trust_dir)
{
  SignatureCheck out;
  const fs::path sig_path {manifest_path.string() + ".minisig"};
  std::error_code ec;
  if (!fs::exists(sig_path, ec)) {
    return out;
  }
  const auto sig_text = read_file(sig_path);
  auto sig = sig_text ? parse_minisign_signature(*sig_text)
                      : std::expected<MinisignSignature, std::string> {
                            std::unexpected("cannot read")};
  if (!sig) {
    out.state = std::format("invalid: {}", sig.error());
    out.problem = std::format("{}: {}", sig_path.string(), sig.error());
    return out;
  }
  auto keys = cuts::load_trusted_cut_keys(trust_dir);
  const auto key_id = sig->key_id_hex();
  const auto known = keys
      && std::ranges::any_of(*keys,
                             [&](const MinisignPublicKey& k)
                             { return k.key_id_hex() == key_id; });
  if (!known) {
    out.state = std::format("untrusted {}", key_id);
  } else if (auto v = verify_minisign(text, *sig, *keys); !v) {
    out.state = std::format("invalid: {}", v.error());
    out.problem = std::format("{}: the release signature does not verify ({})",
                              sig_path.string(),
                              v.error());
  } else {
    out.state = std::format("verified {}", key_id);
  }
  return out;
}

std::expected<SignedManifest, std::string> load_signed(
    const fs::path& manifest_path, const fs::path& trust_dir)
{
  const auto text = read_file(manifest_path);
  if (!text) {
    return std::unexpected(
        std::format("cannot read {}", manifest_path.string()));
  }
  auto m = parse(*text);
  if (!m) {
    return std::unexpected(
        std::format("{}: {}", manifest_path.string(), m.error()));
  }
  auto sig = check_signature(manifest_path, *text, trust_dir);
  if (!sig.problem.empty()) {
    return std::unexpected(std::move(sig.problem));
  }
  SignedManifest out {
      .manifest_path = manifest_path,
      .prefix =
          (manifest_path.parent_path() / m->prefix_relpath).lexically_normal(),
      .manifest = std::move(*m),
      .signature = std::move(sig.state),
  };
  return out;
}

fs::path running_manifest_path()
{
  const auto exe_dir = executable_directory();
  if (exe_dir.empty()) {
    return {};
  }
  return (exe_dir / fs::path {k_install_manifest_relpath}).lexically_normal();
}

Report verify(const fs::path& manifest_path,
              const fs::path& running_exe,
              const fs::path& trust_dir)
{
  Report r {.manifest = manifest_path};
  const auto text = read_file(manifest_path);
  if (!text) {
    r.problems.push_back(std::format("cannot read {}", manifest_path.string()));
    return r;
  }
  auto m = parse(*text);
  if (!m) {
    r.problems.push_back(
        std::format("{}: {}", manifest_path.string(), m.error()));
    return r;
  }
  r.version = m->version;
  if (!m->source_commit.empty()) {
    r.source = std::format(
        "commit {}{}", m->source_commit, m->source_dirty ? " (dirty)" : "");
  }
  r.prefix =
      (manifest_path.parent_path() / m->prefix_relpath).lexically_normal();

  for (const auto& s : m->subjects) {
    const auto file = r.prefix / s.name;
    const auto sha = sha256_file_hex(file);
    if (!sha) {
      r.problems.push_back(std::format("{}: missing or unreadable", s.name));
      continue;
    }
    ++r.checked;
    if (*sha != s.sha256) {
      r.problems.push_back(
          std::format("{}: SHA-256 {} differs from the installed {}",
                      s.name,
                      sha->substr(0, 12),
                      s.sha256.substr(0, 12)));
    }
  }
  if (!running_exe.empty()) {
    const auto exe = canonical_or_empty(running_exe);
    const auto bin = canonical_or_empty(r.prefix / m->binary);
    if (exe.empty() || exe != bin) {
      r.problems.push_back(
          std::format("the running gtopt {} is not the installed {}",
                      running_exe.string(),
                      (r.prefix / m->binary).string()));
    }
  }

  // Optional release signature.
  auto sig = check_signature(manifest_path, *text, trust_dir);
  r.signature = std::move(sig.state);
  if (!sig.problem.empty()) {
    r.problems.push_back(std::move(sig.problem));
  }
  return r;
}

fs::path release_trust_dir_for(std::string_view env_value, bool sealed)
{
  if (env_value.empty()) {
    return fs::path {default_release_trust_dir};
  }
  if (!sealed) {
    return fs::path {env_value};
  }
  // Sealed: only a root-owned directory nobody else may write.
#if GTOPT_PLATFORM_POSIX
  struct stat st {};
  const std::string dir {env_value};
  if (::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0
      && (st.st_mode & (mode_t {S_IWGRP} | mode_t {S_IWOTH})) == 0)
  {
    return fs::path {env_value};
  }
#endif
  SPDLOG_WARN(
      "sealed: ignoring ${}={} (not a root-owned directory closed to group "
      "and others); using {}",
      release_trust_env,
      env_value,
      default_release_trust_dir);
  return fs::path {default_release_trust_dir};
}

fs::path release_trust_dir()
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  const char* env = std::getenv(std::string {release_trust_env}.c_str());
  return release_trust_dir_for(
      env != nullptr ? std::string_view {env} : std::string_view {},
      sealed::active());
}

bool verify_requested()
{
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  const char* env = std::getenv(std::string {verify_env}.c_str());
  if (env == nullptr) {
    return false;
  }
  std::string v {env};
  std::ranges::transform(v,
                         v.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::tolower(c)); });
  return v == "1" || v == "true" || v == "on" || v == "yes";
}

bool sealed_default_verify()
{
  return sealed::active() && running_install_detection().installed;
}

std::expected<void, std::string> check_running_binary(bool requested, bool full)
{
  if (!requested && !full) {
    return {};
  }
  const auto exe_dir = executable_directory();
  if (exe_dir.empty()) {
    if (requested) {
      return std::unexpected(
          "Invalid configuration: --verify-binary cannot locate the running "
          "executable on this platform");
    }
    return {};
  }
  const auto manifest =
      (exe_dir / fs::path {k_install_manifest_relpath}).lexically_normal();
  std::error_code ec;
  if (!fs::is_regular_file(manifest, ec)) {
    if (requested) {
      return std::unexpected(std::format(
          "Invalid configuration: --verify-binary: no install manifest {} "
          "(a build tree, or an install made before the manifest existed); "
          "reinstall with `cmake --install`",
          manifest.string()));
    }
    if (running_install_detection().installed) {
      SPDLOG_WARN(
          "Install: no install manifest {} (installed before it existed); "
          "reinstall to get the binary check",
          manifest.string());
    }
    return {};
  }
  const auto r = verify(manifest, running_executable(), release_trust_dir());
  if (!r.ok()) {
    std::string all;
    for (const auto& p : r.problems) {
      all += std::format("\n  - {}", p);
    }
    return std::unexpected(std::format(
        "Invalid installation: the gtopt binary or a solver plugin differs "
        "from the install manifest {}:{}\nReinstall gtopt (`cmake --install`) "
        "or remove the modified file.",
        manifest.string(),
        all));
  }
  SPDLOG_INFO("Install: {} files match the install manifest {} ({}; {}{})",
              r.checked,
              manifest.string(),
              r.version.empty() ? std::string {"no version"} : r.version,
              r.signature,
              r.source.empty() ? std::string {} : "; " + r.source);
  return {};
}

}  // namespace gtopt::install_manifest
