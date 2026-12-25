/**
 * @file      case_credential.cpp
 * @brief     Signed input-case credential
 * @date      2026-12-01
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Parse, verify and enforce `gtopt_case.cred.json`.  The Python twin is
 * `scripts/gtopt_check_fingerprint/_case.py`; both are pinned to the same
 * definition of `inputs_digest` (docs/design/certification-spec.md).
 */

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <map>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <gtopt/attestation.hpp>
#include <gtopt/case_credential.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::case_cred
{

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string q(std::string_view s)
{
  return std::format("\"{}\"", json_escape_string(s));
}

[[nodiscard]] std::string j_str(const JsonValue& v)
{
  return v.is_string() ? v.as<std::string>() : std::string {};
}

/// Integer member: @p dflt when absent / not a number.  A number that is
/// not an exact `int` (1.5, 1e300, -1e300) throws: `members()` prefixes
/// the member name and the parser returns it as its error, instead of the
/// undefined float->int conversion.
[[nodiscard]] int j_int(const JsonValue& v, int dflt = 0)
{
  if (!v.is_number()) {
    return dflt;
  }
  const auto d = v.as<double>();
  if (const auto i = checked_integral<int>(d)) {
    return *i;
  }
  throw std::invalid_argument(std::format("{} is not an integer", d));
}

/// Non-negative 64-bit count / size member, same rules as `j_int`.
[[nodiscard]] std::uint64_t j_u64(const JsonValue& v)
{
  if (!v.is_number()) {
    return 0;
  }
  const auto d = v.as<double>();
  if (const auto i = checked_integral<std::uint64_t>(d)) {
    return *i;
  }
  throw std::invalid_argument(
      std::format("{} is not a non-negative integer", d));
}

template<typename F>
void members(const JsonValue& obj, const F& f)
{
  if (!obj.is_class()) {
    return;
  }
  for (const auto& jp : obj) {
    if (jp.name) {
      const std::string_view name {jp.name->data(), jp.name->size()};
      try {
        f(name, jp.value);
      } catch (const std::invalid_argument& e) {
        // Prefix the member path: "payload: num_cuts: -1 is not ...".
        throw std::invalid_argument(std::format("{}: {}", name, e.what()));
      }
    }
  }
}

template<typename F>
void items(const JsonValue& arr, const F& f)
{
  if (!arr.is_array()) {
    return;
  }
  for (const auto& jp : arr) {
    f(jp.value);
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

[[nodiscard]] std::string absolute_normal(const fs::path& path)
{
  std::error_code ec;
  const auto abs = fs::absolute(path, ec);
  return (ec ? path : abs).lexically_normal().string();
}

/// Largest signature file and LP-fingerprint reference file read here
/// (`credential_max_bytes` is the cap of a credential).
constexpr std::size_t cred_signature_max_bytes = 64UZ * 1024;
constexpr std::size_t cred_reference_max_bytes = 1024UZ * 1024 * 1024;

/// Why @p p, which the case names, must not be opened: outside the path
/// sandbox, or not a regular file (a device or a FIFO never ends).
/// nullopt when it may be opened, or does not exist.
[[nodiscard]] std::optional<std::string> cred_file_refusal(const fs::path& p)
{
  if (auto ok = sandbox_check(p, SandboxAccess::read); !ok) {
    return std::move(ok.error());
  }
  std::error_code ec;
  const auto st = fs::status(p, ec);
  if (fs::exists(st) && !fs::is_regular_file(st)) {
    return std::format("{} is not a regular file", p.string());
  }
  return std::nullopt;
}

/// Content of a file of the case, at most @p max_bytes.  nullopt when it
/// does not exist (or cannot be opened), an error when it is refused.
[[nodiscard]] std::expected<std::optional<std::string>, std::string> read_bytes(
    const fs::path& p, std::size_t max_bytes)
{
  if (auto why = cred_file_refusal(p)) {
    return std::unexpected(std::move(*why));
  }
  auto in = sandbox_ifstream(p, std::ios::binary);
  if (!in || !in.is_open()) {
    return std::optional<std::string> {};
  }
  // Bounded by what is read, not by the size the file claims.
  constexpr std::size_t chunk = 64UZ * 1024;
  std::string out;
  std::vector<char> buf(chunk);
  while (in) {
    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    out.append(buf.data(), static_cast<std::size_t>(in.gcount()));
    if (out.size() > max_bytes) {
      return std::unexpected(std::format(
          "{} is larger than the {}-byte limit", p.string(), max_bytes));
    }
  }
  return std::optional<std::string> {std::move(out)};
}

[[nodiscard]] std::string utc_now()
{
  const auto now = std::chrono::floor<std::chrono::seconds>(
      std::chrono::system_clock::now());
  return std::format("{:%FT%TZ}", now);
}

[[nodiscard]] std::string short_hash(std::string_view h)
{
  return std::string {h.substr(0, 12)};
}

[[nodiscard]] std::string join(const std::vector<std::string>& v,
                               std::string_view sep)
{
  std::string out;
  for (const auto& s : v) {
    if (!out.empty()) {
      out += sep;
    }
    out += s;
  }
  return out;
}

/// Element digests (`uid -> exact`) per class of a reference
/// fingerprint file (`write_lp_fingerprint`, level >= 2).
[[nodiscard]] std::map<std::string, std::map<std::string, std::string>>
read_reference_elements(const fs::path& path)
{
  std::map<std::string, std::map<std::string, std::string>> out;
  const auto text = read_bytes(path, cred_reference_max_bytes)
                        .value_or(std::optional<std::string> {});
  if (!text || validate_json_syntax(*text)) {
    return out;  // unreadable: only the element names are lost
  }
  try {
    const JsonValue doc {daw::string_view {text->data(), text->size()}};
    members(doc,
            [&](std::string_view n, const JsonValue& v)
            {
              if (n != "values") {
                return;
              }
              members(v,
                      [&](std::string_view m, const JsonValue& classes)
                      {
                        if (m != "classes") {
                          return;
                        }
                        items(classes,
                              [&](const JsonValue& cls)
                              {
                                std::string name;
                                std::map<std::string, std::string> elems;
                                members(
                                    cls,
                                    [&](std::string_view k, const JsonValue& x)
                                    {
                                      if (k == "class") {
                                        name = j_str(x);
                                      } else if (k == "elements") {
                                        items(x,
                                              [&](const JsonValue& e)
                                              {
                                                std::string uid;
                                                std::string exact;
                                                members(
                                                    e,
                                                    [&](std::string_view f,
                                                        const JsonValue& y)
                                                    {
                                                      if (f == "uid") {
                                                        uid = std::to_string(
                                                            j_int(y));
                                                      } else if (f == "exact") {
                                                        exact = j_str(y);
                                                      }
                                                    });
                                                elems.emplace(uid, exact);
                                              });
                                      }
                                    });
                                out.emplace(std::move(name), std::move(elems));
                              });
                      });
            });
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // An unreadable reference only loses the element names.
  }
  return out;
}

/// Problems of one pinned cell against the built fingerprint: the root,
/// then the classes (class nodes), then the elements (reference file),
/// in the style of `gtopt_check_fingerprint values-diff`.
[[nodiscard]] std::vector<std::string> diff_fingerprint(
    const CredentialCell& want, const LpFingerprint& have, const fs::path& dir)
{
  std::vector<std::string> out;
  const auto cell = std::format(
      "LP fingerprint scene {} phase {}", want.scene_uid, want.phase_uid);
  if (!want.structural.empty() && want.structural != have.structural_hash) {
    out.push_back(
        std::format("{}: structure changed (structural {} != "
                    "certified {})",
                    cell,
                    short_hash(have.structural_hash),
                    short_hash(want.structural)));
  }
  if (!want.flat.empty() && !have.flat_hash.empty()
      && want.flat != have.flat_hash)
  {
    out.push_back(std::format("{}: flat LP {} != certified {}",
                              cell,
                              short_hash(have.flat_hash),
                              short_hash(want.flat)));
  }
  const bool values_pinned = !want.values_exact.empty();
  if (!values_pinned || want.values_exact == have.values_exact) {
    return out;
  }
  std::vector<std::string> what;
  std::map<std::string, const FingerprintClassDigest*> have_cls;
  for (const auto& c : have.value_classes) {
    have_cls.emplace(c.class_name, &c);
  }
  const auto ref = want.reference.empty()
      ? std::map<std::string, std::map<std::string, std::string>> {}
      : read_reference_elements(dir / want.reference);
  for (const auto& [name, digest] : want.classes) {
    const auto it = have_cls.find(name);
    if (it == have_cls.end()) {
      what.push_back(std::format("REMOVED {}", name));
      continue;
    }
    if (it->second->exact == digest) {
      continue;
    }
    const auto rit = ref.find(name);
    if (rit == ref.end()) {
      what.push_back(std::format("CHANGED {}", name));
      continue;
    }
    std::set<std::string> seen;
    for (const auto& e : it->second->elements) {
      const auto uid = std::to_string(static_cast<int>(e.uid));
      seen.insert(uid);
      const auto eit = rit->second.find(uid);
      if (eit == rit->second.end()) {
        what.push_back(std::format("ADDED {} uid={}", name, uid));
      } else if (eit->second != e.exact) {
        what.push_back(std::format("CHANGED {} uid={}", name, uid));
      }
    }
    for (const auto& uid : rit->second | std::views::keys) {
      if (!seen.contains(uid)) {
        what.push_back(std::format("REMOVED {} uid={}", name, uid));
      }
    }
  }
  for (const auto& name : have_cls | std::views::keys) {
    if (!want.classes.empty() && !want.classes.contains(name)) {
      what.push_back(std::format("ADDED {}", name));
    }
  }
  out.push_back(std::format("{}: values {} != certified {}{}{}",
                            cell,
                            short_hash(have.values_exact),
                            short_hash(want.values_exact),
                            what.empty() ? "" : ": ",
                            join(what, ", ")));
  return out;
}

}  // namespace

std::expected<CredentialCell, std::string> cell_from_fingerprint_file(
    const fs::path& path)
{
  const auto read = read_bytes(path, cred_reference_max_bytes);
  if (!read) {
    return std::unexpected(read.error());
  }
  const auto& text = *read;
  if (!text) {
    return std::unexpected(std::format("cannot read {}", path.string()));
  }
  if (auto err = validate_json_syntax(*text)) {
    return std::unexpected(
        std::format("{}: invalid JSON {}", path.string(), *err));
  }
  CredentialCell cell;
  try {
    const JsonValue doc {daw::string_view {text->data(), text->size()}};
    members(doc,
            [&](std::string_view n, const JsonValue& v)
            {
              if (n == "scene_uid") {
                cell.scene_uid = j_int(v);
              } else if (n == "phase_uid") {
                cell.phase_uid = j_int(v);
              } else if (n == "structural") {
                members(v,
                        [&](std::string_view m, const JsonValue& x)
                        {
                          if (m == "hash") {
                            cell.structural = j_str(x);
                          }
                        });
              } else if (n == "flat") {
                members(v,
                        [&](std::string_view m, const JsonValue& x)
                        {
                          if (m == "sha256") {
                            cell.flat = j_str(x);
                          }
                        });
              } else if (n == "values") {
                members(v,
                        [&](std::string_view m, const JsonValue& x)
                        {
                          if (m == "exact") {
                            cell.values_exact = j_str(x);
                          } else if (m == "rounded") {
                            cell.values_rounded = j_str(x);
                          } else if (m == "classes") {
                            items(x,
                                  [&](const JsonValue& c)
                                  {
                                    std::string name;
                                    std::string exact;
                                    members(c,
                                            [&](std::string_view k,
                                                const JsonValue& y)
                                            {
                                              if (k == "class") {
                                                name = j_str(y);
                                              } else if (k == "exact") {
                                                exact = j_str(y);
                                              }
                                            });
                                    cell.classes.emplace(std::move(name),
                                                         std::move(exact));
                                  });
                          }
                        });
              }
            });
  } catch (const std::exception& e) {
    return std::unexpected(std::format(
        "{}: malformed fingerprint file ({})", path.string(), e.what()));
  }
  if (cell.structural.empty()) {
    return std::unexpected(
        std::format("{}: not a gtopt LP fingerprint file", path.string()));
  }
  return cell;
}

std::string_view table_check_name(TableCheck t) noexcept
{
  switch (t) {
    case TableCheck::skip:
      return "skipped";
    case TableCheck::hash:
      return "hashed";
    case TableCheck::manifest:
      return "manifest";
  }
  return "skipped";
}

bool cheap_role(std::string_view role) noexcept
{
  return role == manifest_role::planning_json
      || role == manifest_role::system_file || role == manifest_role::pampl
      || role == manifest_role::solver_param_file;
}

fs::path credential_path_for(const fs::path& planning_json)
{
  return planning_json.parent_path() / credential_file_name;
}

bool security_checks_full()
{
  return costly_security_checks_enabled();
}

std::string compute_inputs_digest(const std::vector<CredentialFile>& inputs)
{
  std::vector<std::pair<std::string, std::string>> rows;
  rows.reserve(inputs.size());
  for (const auto& e : inputs) {
    rows.emplace_back(e.path, e.sha256);
  }
  return sha256_hex(attestation::sha256sums_text(std::move(rows)));
}

std::expected<CaseCredential, std::string> parse_credential(
    std::string_view json)
{
  try {
    const auto first = json.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
      return std::unexpected("empty credential");
    }
    json.remove_prefix(first);
    if (auto err = validate_json_syntax(json)) {
      return std::unexpected(std::format("credential: invalid JSON {}", *err));
    }
    const JsonValue doc {daw::string_view {json.data(), json.size()}};
    if (!doc.is_class()) {
      return std::unexpected("credential is not a JSON object");
    }
    CaseCredential c;
    std::string format;
    std::string error;
    const auto predicate = [&](std::string_view name, const JsonValue& v)
    {
      if (name == "format") {
        format = j_str(v);
      } else if (name == "format_version") {
        c.format_version = j_int(v, 0);
      } else if (name == "status") {
        c.status = j_str(v);
      } else if (name == "expires_at") {
        c.expires_at = j_str(v);
      } else if (name == "certification") {
        members(v,
                [&](std::string_view n, const JsonValue& x)
                {
                  if (n == "level") {
                    c.certification_level = j_str(x);
                  } else if (n == "key_id") {
                    c.certification_key_id = j_str(x);
                  }
                });
      } else if (name == "producer") {
        members(v,
                [&](std::string_view n, const JsonValue& x)
                {
                  if (n == "tool") {
                    c.tool = j_str(x);
                  } else if (n == "version") {
                    c.version = j_str(x);
                  } else if (n == "git_sha") {
                    c.git_sha = j_str(x);
                  } else if (n == "created_at") {
                    c.created_at = j_str(x);
                  } else if (n == "author") {
                    c.author = j_str(x);
                  }
                });
      } else if (name == "source") {
        members(v,
                [&](std::string_view n, const JsonValue& x)
                {
                  if (n == "description") {
                    c.source_description = j_str(x);
                  } else if (n == "source_hash") {
                    c.source_hash = j_str(x);
                  }
                });
      } else if (name == "case") {
        members(v,
                [&](std::string_view n, const JsonValue& x)
                {
                  if (n == "name") {
                    c.case_name = j_str(x);
                  } else if (n == "model_options_sha256") {
                    c.model_options_sha256 = j_str(x);
                  }
                });
      } else if (name == "inputs") {
        items(v,
              [&](const JsonValue& x)
              {
                CredentialFile f;
                members(x,
                        [&](std::string_view n, const JsonValue& y)
                        {
                          if (n == "role") {
                            f.role = j_str(y);
                          } else if (n == "path") {
                            f.path = j_str(y);
                          } else if (n == "size") {
                            f.size = j_u64(y);
                          }
                        });
                if (const auto why = unsafe_relative_path(f.path);
                    why && error.empty())
                {
                  error = std::format(
                      "inputs: path '{}' {}: it must be relative to and "
                      "inside the credential directory",
                      f.path,
                      *why);
                }
                c.inputs.push_back(std::move(f));
              });
      } else if (name == "inputs_digest") {
        c.inputs_digest = j_str(v);
      } else if (name == "lp_fingerprint") {
        members(v,
                [&](std::string_view n, const JsonValue& x)
                {
                  if (n == "level") {
                    c.fingerprint_level = j_int(x, 0);
                  } else if (n == "cells") {
                    items(x,
                          [&](const JsonValue& y)
                          {
                            CredentialCell cell;
                            members(y,
                                    [&](std::string_view m, const JsonValue& z)
                                    {
                                      if (m == "scene_uid") {
                                        cell.scene_uid = j_int(z);
                                      } else if (m == "phase_uid") {
                                        cell.phase_uid = j_int(z);
                                      } else if (m == "structural") {
                                        cell.structural = j_str(z);
                                      } else if (m == "values_exact") {
                                        cell.values_exact = j_str(z);
                                      } else if (m == "values_rounded") {
                                        cell.values_rounded = j_str(z);
                                      } else if (m == "flat") {
                                        cell.flat = j_str(z);
                                      } else if (m == "reference") {
                                        cell.reference = j_str(z);
                                      } else if (m == "classes") {
                                        members(z,
                                                [&](std::string_view k,
                                                    const JsonValue& w)
                                                {
                                                  cell.classes.emplace(
                                                      std::string {k},
                                                      j_str(w));
                                                });
                                      }
                                    });
                            c.cells.push_back(std::move(cell));
                          });
                  }
                });
      } else if (name == "cuts") {
        items(v,
              [&](const JsonValue& x)
              {
                CredentialCut cut;
                members(x,
                        [&](std::string_view n, const JsonValue& y)
                        {
                          if (n == "cut_manifest_id") {
                            cut.cut_manifest_id = j_str(y);
                          } else if (n == "payload_sha256") {
                            cut.payload_sha256 = j_str(y);
                          } else if (n == "path") {
                            cut.path = j_str(y);
                          }
                        });
                if (!is_sha256(cut.payload_sha256) && error.empty()) {
                  error = "cuts: malformed payload_sha256";
                }
                c.cuts.push_back(std::move(cut));
              });
      } else if (name == "state_variables") {
        c.has_state_variables = true;
        items(
            v,
            [&](const JsonValue& x)
            {
              CredentialState st;
              members(x,
                      [&](std::string_view n, const JsonValue& y)
                      {
                        if (n == "class") {
                          st.cls = j_str(y);
                        } else if (n == "name") {
                          st.name = j_str(y);
                        } else if (n == "uid") {
                          st.uid = j_int(y, -1);
                        } else if (n == "attribute") {
                          st.attribute = j_str(y);
                        } else if (n == "unit") {
                          st.unit = j_str(y);
                        }
                      });
              if (error.empty()) {
                if (st.name.empty() || st.attribute.empty()) {
                  error =
                      "state_variables: an entry without name or "
                      "attribute";
                } else if (auto u = cuts::validate_unit(st.unit); !u) {
                  error = std::format(
                      "state_variables: {}:{}: {}", st.cls, st.name, u.error());
                }
              }
              c.state_variables.push_back(std::move(st));
            });
      }
    };
    std::string type;
    std::string predicate_type;
    std::map<std::string, std::string, std::less<>> subject;
    members(
        doc,
        [&](std::string_view name, const JsonValue& v)
        {
          if (name == "_type") {
            type = j_str(v);
          } else if (name == "predicateType") {
            predicate_type = j_str(v);
          } else if (name == "predicate") {
            members(v, predicate);
          } else if (name == "subject") {
            items(v,
                  [&](const JsonValue& x)
                  {
                    std::string sname;
                    std::string sha;
                    members(x,
                            [&](std::string_view n, const JsonValue& y)
                            {
                              if (n == "name") {
                                sname = j_str(y);
                              } else if (n == "digest") {
                                members(
                                    y,
                                    [&](std::string_view a, const JsonValue& b)
                                    {
                                      if (a == "sha256") {
                                        sha = j_str(b);
                                      }
                                    });
                              }
                            });
                    if (!subject.emplace(sname, sha).second && error.empty()) {
                      error =
                          std::format("subject: duplicate name '{}'", sname);
                    }
                  });
          }
        });
    if (type != attestation::statement_type
        || predicate_type != attestation::credential_predicate_type)
    {
      return std::unexpected(std::format(
          "not a case credential (in-toto _type '{}', predicateType '{}'; "
          "expected '{}', '{}')",
          type,
          predicate_type,
          attestation::statement_type,
          attestation::credential_predicate_type));
    }
    // The digests live in `subject`, the roles and sizes in
    // `predicate.inputs`: both must name the same files.
    for (auto& f : c.inputs) {
      const auto it = subject.find(f.path);
      if (it == subject.end()) {
        if (error.empty()) {
          error = std::format("inputs: '{}' has no subject entry", f.path);
        }
        continue;
      }
      f.sha256 = it->second;
      subject.erase(it);
      if (!is_sha256(f.sha256) && error.empty()) {
        error = std::format("subject: '{}' has a malformed sha256", f.path);
      }
    }
    if (!subject.empty() && error.empty()) {
      error = std::format("subject: '{}' has no inputs entry",
                          subject.begin()->first);
    }
    // An LP-fingerprint reference file is read from below the credential
    // directory: an absolute (it replaced the directory) or `..` path is
    // refused, as for `inputs[].path`.
    for (const auto& cell : c.cells) {
      if (cell.reference.empty() || !error.empty()) {
        continue;
      }
      if (const auto why = unsafe_relative_path(cell.reference)) {
        error = std::format(
            "lp_fingerprint.cells: reference '{}' {}: it must be relative "
            "to and inside the credential directory",
            cell.reference,
            *why);
      }
    }
    if (format != credential_format) {
      return std::unexpected(
          std::format("not a case credential (format '{}', expected '{}')",
                      format,
                      credential_format));
    }
    if (c.format_version < 1 || c.format_version > credential_format_version) {
      return std::unexpected(
          std::format("unsupported credential format_version {} (this gtopt "
                      "reads up to {})",
                      c.format_version,
                      credential_format_version));
    }
    if (!error.empty()) {
      return std::unexpected(std::move(error));
    }
    if (c.fingerprint_level < 0 || c.fingerprint_level > 3) {
      return std::unexpected("lp_fingerprint.level must be 0..3");
    }
    return c;
  } catch (const daw::json::json_exception& e) {
    return std::unexpected(
        std::format("malformed credential JSON ({})", e.reason()));
  } catch (const std::exception& e) {
    return std::unexpected(std::format("malformed credential: {}", e.what()));
  }
}

// ─── Report ───────────────────────────────────────────────────────────────

std::string_view CaseVerifyReport::signature_state() const
{
  if (!has_credential) {
    return "no-credential";
  }
  if (!has_signature) {
    return "unsigned";
  }
  return signature_ok ? "verified" : "invalid";
}

std::string CaseVerifyReport::to_json() const
{
  std::string probs;
  for (const auto& p : problems) {
    probs += (probs.empty() ? "" : ", ") + q(p);
  }
  std::string nts;
  for (const auto& n : notes) {
    nts += (nts.empty() ? "" : ", ") + q(n);
  }
  const auto& c = credential;
  return std::format(
      "{{\"path\": {}, \"case_credential_id\": {}, \"signature\": {}, "
      "\"key_id\": {}, \"signer_public_key\": {}, \"status\": {}, "
      "\"tool\": {}, \"version\": {}, "
      "\"author\": {}, \"created_at\": {}, \"source\": {}, "
      "\"source_hash\": {}, \"inputs_digest\": {}, \"files_verified\": {}, "
      "\"tables_skipped\": {}, \"tables_deferred\": {}, \"problems\": [{}], "
      "\"notes\": [{}]}}",
      q(path.string()),
      q(credential_id),
      q(signature_state()),
      q(key_id),
      q(signer_public_key),
      q(c ? c->status : std::string {}),
      q(c ? c->tool : std::string {}),
      q(c ? c->version : std::string {}),
      q(c ? c->author : std::string {}),
      q(c ? c->created_at : std::string {}),
      q(c ? c->source_description : std::string {}),
      q(c ? c->source_hash : std::string {}),
      q(c ? c->inputs_digest : std::string {}),
      files_verified,
      tables_skipped,
      tables_deferred,
      probs,
      nts);
}

CaseVerifyReport verify_credential(
    const fs::path& cred_path,
    const std::vector<fs::path>& planning_files,
    const std::vector<MinisignPublicKey>& trusted,
    std::string_view now_utc,
    TableCheck tables,
    const std::set<std::string>& revoked)
{
  CaseVerifyReport r;
  r.path = cred_path;
  const auto read = read_bytes(cred_path, credential_max_bytes);
  if (!read) {
    r.has_credential = true;  // there is one, but it is refused
    r.problems.push_back(std::format("case credential: {}", read.error()));
    return r;
  }
  const auto& text = *read;
  if (!text) {
    r.problems.push_back(
        std::format("no case credential ({}): hand-written or legacy case, "
                    "its inputs are not certified",
                    cred_path.string()));
    return r;
  }
  r.has_credential = true;
  r.credential_id = sha256_hex(*text);
  auto cred = parse_credential(*text);
  if (!cred) {
    r.problems.push_back(
        std::format("{}: {}", cred_path.string(), cred.error()));
    return r;
  }
  r.credential = *cred;
  const auto& c = *cred;

  // ── signature ─────────────────────────────────────────────────────
  const fs::path spath = cred_path.string() + std::string {signature_suffix};
  const auto sig_read = read_bytes(spath, cred_signature_max_bytes);
  if (!sig_read) {
    r.problems.push_back(
        std::format("credential signature: {}", sig_read.error()));
  } else if (const auto& sig_text = *sig_read; !sig_text) {
    r.problems.push_back(std::format(
        "unsigned: no signature {} (status '{}')", spath.string(), c.status));
  } else {
    r.has_signature = true;
    auto sig = parse_minisign_signature(*sig_text);
    if (!sig) {
      r.problems.push_back(std::format("{}: {}", spath.string(), sig.error()));
    } else {
      r.key_id = sig->key_id_hex();
      if (revoked.contains(r.key_id)) {
        r.problems.push_back(std::format(
            "signed by key {}, which is revoked ({} of the trust dir): "
            "ask the case owner to re-certify with a current key",
            r.key_id,
            revoked_list_name));
      } else if (trusted.empty()) {
        r.problems.push_back(std::format(
            "signed by key {} but no trusted case key is configured "
            "(integrity_options.case_trust_dir, ${}, {})",
            r.key_id,
            trust_dir_env,
            default_trust_dir));
      } else if (auto ok = verify_minisign(*text, *sig, trusted); ok) {
        r.signature_ok = true;
        // verify_minisign uses the first trusted key with the signature's
        // key id: record that key (the policy pins full keys, not ids).
        if (const auto it = std::ranges::find(
                trusted, sig->key_id, &MinisignPublicKey::key_id);
            it != trusted.end())
        {
          r.signer_public_key = it->base64();
        }
      } else {
        r.problems.push_back(
            std::format("credential signature: {}", ok.error()));
      }
    }
  }

  // ── expiry, digest ────────────────────────────────────────────────
  if (!c.expires_at.empty() && !now_utc.empty() && now_utc > c.expires_at) {
    r.problems.push_back(
        std::format("the credential expired at {}", c.expires_at));
  }
  if (const auto digest = compute_inputs_digest(c.inputs);
      digest != c.inputs_digest)
  {
    r.problems.push_back(
        std::format("inputs_digest {} does not match the listed inputs ({})",
                    short_hash(c.inputs_digest),
                    short_hash(digest)));
  }

  // ── the planning files must be certified ─────────────────────────
  const auto cred_dir = fs::path(absolute_normal(cred_path)).parent_path();
  std::set<std::string> planning_rel;
  for (const auto& pf : planning_files) {
    const auto rel = fs::path(absolute_normal(pf))
                         .lexically_relative(cred_dir)
                         .generic_string();
    planning_rel.insert(rel);
    const auto it = std::ranges::find_if(
        c.inputs, [&](const CredentialFile& f) { return f.path == rel; });
    if (it == c.inputs.end()) {
      r.problems.push_back(std::format(
          "planning file {} is not certified by {}", rel, cred_path.string()));
    }
  }

  // ── file hashes ───────────────────────────────────────────────────
  for (const auto& f : c.inputs) {
    const bool cheap = cheap_role(f.role) || planning_rel.contains(f.path);
    if (!cheap) {
      if (tables == TableCheck::skip) {
        ++r.tables_skipped;
        continue;
      }
      if (tables == TableCheck::manifest) {
        ++r.tables_deferred;
        continue;
      }
    }
    const auto abs = cred_dir / f.path;
    if (const auto why = cred_file_refusal(abs)) {
      r.problems.push_back(std::format("certified file: {}", *why));
      continue;
    }
    const auto actual = sha256_file_hex(abs);
    if (!actual) {
      r.problems.push_back(
          std::format("certified file {} is missing or unreadable", f.path));
      continue;
    }
    if (*actual != f.sha256) {
      r.problems.push_back(
          std::format("{} was modified: certified sha256 {}, actual {}",
                      f.path,
                      f.sha256,
                      *actual));
      continue;
    }
    ++r.files_verified;
  }
  return r;
}

std::vector<std::string> check_against_manifest(
    CaseVerifyReport& report, const std::vector<ManifestEntry>& entries)
{
  std::vector<std::string> out;
  if (!report.credential) {
    return out;
  }
  std::map<std::string, const ManifestEntry*> by_path;
  for (const auto& e : entries) {
    by_path.emplace(e.abs_path, &e);
  }
  const auto cred_dir = fs::path(absolute_normal(report.path)).parent_path();
  std::size_t not_read = 0;
  for (const auto& f : report.credential->inputs) {
    if (cheap_role(f.role)) {
      continue;
    }
    const auto abs = absolute_normal(cred_dir / f.path);
    const auto it = by_path.find(abs);
    if (it == by_path.end()) {
      ++not_read;
      continue;
    }
    if (it->second->sha256.empty()) {
      out.push_back(std::format("{} was read but could not be hashed", f.path));
    } else if (it->second->sha256 != f.sha256) {
      out.push_back(std::format("{} was modified: certified sha256 {}, read {}",
                                f.path,
                                f.sha256,
                                it->second->sha256));
    } else {
      ++report.files_verified;
    }
  }
  if (not_read > 0) {
    report.notes.push_back(std::format(
        "{} certified data file(s) were not read by this run", not_read));
  }
  report.problems.insert(report.problems.end(), out.begin(), out.end());
  return out;
}

std::set<std::string> load_revoked_key_ids(const fs::path& trust_dir)
{
  std::set<std::string> out;
  std::ifstream in(trust_dir / revoked_list_name);
  std::string line;
  while (std::getline(in, line)) {
    const auto first = line.find_first_not_of(" \t");
    if (first == std::string::npos || line[first] == '#') {
      continue;
    }
    const auto end = line.find_first_of(" \t\r", first);
    auto id = line.substr(first, end == std::string::npos ? end : end - first);
    std::ranges::transform(id,
                           id.begin(),
                           [](unsigned char c)
                           { return static_cast<char>(std::toupper(c)); });
    out.insert(std::move(id));
  }
  return out;
}

std::string resolve_trust_dir(const std::string& option)
{
  if (!option.empty()) {
    return option;
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  if (const char* env = std::getenv(std::string {trust_dir_env}.c_str());
      env != nullptr && *env != '\0')
  {
    return env;
  }
  return std::string {default_trust_dir};
}

// ─── Guard ────────────────────────────────────────────────────────────────

CaseCredentialGuard& CaseCredentialGuard::instance()
{
  static CaseCredentialGuard guard;
  return guard;
}

void CaseCredentialGuard::reset()
{
  const std::scoped_lock lock(m_mutex_);
  m_active_ = false;
  m_mode_ = VerifyMode::warn;
  m_tables_ = TableCheck::skip;
  m_reports_.clear();
  m_stages_.clear();
  m_violations_.clear();
}

bool CaseCredentialGuard::active() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_active_;
}

std::vector<CaseVerifyReport> CaseCredentialGuard::reports() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_reports_;
}

VerifyMode CaseCredentialGuard::mode() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_mode_;
}

std::string CaseCredentialGuard::credential_id() const
{
  const std::scoped_lock lock(m_mutex_);
  std::vector<std::string> ids;
  for (const auto& r : m_reports_) {
    if (!r.credential_id.empty()) {
      ids.push_back(r.credential_id);
    }
  }
  return join(ids, ",");
}

std::string CaseCredentialGuard::manifest_json() const
{
  const std::scoped_lock lock(m_mutex_);
  if (!m_active_) {
    return {};
  }
  std::string stages;
  for (const auto& s : m_stages_) {
    stages += (stages.empty() ? "" : ", ") + q(s);
  }
  std::string viol;
  for (const auto& v : m_violations_) {
    viol += (viol.empty() ? "" : ", ") + q(v);
  }
  std::string creds;
  for (const auto& r : m_reports_) {
    creds += (creds.empty() ? "" : ", ") + r.to_json();
  }
  return std::format(
      "{{\"mode\": {}, \"tables\": {}, \"checked\": [{}], \"result\": {}, "
      "\"violations\": [{}], \"credentials\": [{}]}}",
      q(cuts::cut_verify_mode_name(m_mode_)),
      q(table_check_name(m_tables_)),
      stages,
      q(m_violations_.empty() ? "pass" : "violated"),
      viol,
      creds);
}

void CaseCredentialGuard::publish_to_manifest() const
{
  RunManifest::instance().set_case_credential(credential_id(), manifest_json());
}

std::expected<void, std::string> CaseCredentialGuard::conclude(
    std::string_view stage, const std::vector<std::string>& problems)
{
  VerifyMode mode {};
  {
    const std::scoped_lock lock(m_mutex_);
    m_stages_.emplace_back(stage);
    m_violations_.insert(m_violations_.end(), problems.begin(), problems.end());
    mode = m_mode_;
  }
  publish_to_manifest();
  if (problems.empty()) {
    return {};
  }
  if (mode == VerifyMode::strict) {
    return std::unexpected(
        std::format("Invalid case credential (input_verify=strict, {}): {}",
                    stage,
                    join(problems, "; ")));
  }
  for (const auto& p : problems) {
    SPDLOG_WARN("Case credential ({}, input_verify=warn): {}", stage, p);
  }
  return {};
}

std::expected<CaseCredentialGuard::Activation, std::string>
CaseCredentialGuard::activate(VerifyMode mode,
                              const std::vector<std::string>& planning_files,
                              const std::string& credential_override,
                              const std::string& trust_dir,
                              bool manifest_on,
                              bool full)
{
  reset();
  Activation act;
  if (mode == VerifyMode::off) {
    return act;
  }

  // Group the planning files by their credential (one per directory, or
  // the explicit override for all of them).
  std::map<std::string, std::vector<fs::path>> groups;
  for (const auto& pf : planning_files) {
    const auto cred = credential_override.empty()
        ? credential_path_for(fs::path(absolute_normal(pf)))
        : fs::path(credential_override);
    groups[cred.string()].emplace_back(pf);
  }

  // Pass 1 (parse only, cheap): a pinned LP fingerprint needs the run
  // manifest, which then also carries the table hashes.
  for (const auto& path : groups | std::views::keys) {
    // A refused credential is reported by verify_credential below.
    if (const auto text = read_bytes(path, credential_max_bytes)
                              .value_or(std::optional<std::string> {}))
    {
      if (auto c = parse_credential(*text); c && !c->cells.empty()) {
        const bool values = std::ranges::any_of(
            c->cells,
            [](const CredentialCell& x) { return !x.values_exact.empty(); });
        act.required_fingerprint_level =
            std::max({act.required_fingerprint_level,
                      c->fingerprint_level,
                      values ? 2 : 1});
      }
    }
  }
  auto tables = TableCheck::skip;
  if (manifest_on) {
    tables = TableCheck::manifest;
  } else if (full) {
    tables = TableCheck::hash;
  }

  std::vector<std::string> problems;
  auto keys = cuts::load_trusted_cut_keys(trust_dir);
  if (!keys) {
    problems.push_back(keys.error());
    keys = std::vector<MinisignPublicKey> {};
  }
  const auto revoked = load_revoked_key_ids(trust_dir);

  const auto now = utc_now();
  std::vector<CaseVerifyReport> reports;
  for (const auto& [path, files] : groups) {
    auto r = verify_credential(path, files, *keys, now, tables, revoked);
    if (!r.has_credential && mode == VerifyMode::warn) {
      SPDLOG_INFO(
          "Case: {} has no credential ({}): hand-written or legacy "
          "case, inputs not certified",
          files.front().string(),
          path);
    } else if (r.problems.empty() && r.credential.has_value()) {
      const auto& c = *r.credential;
      SPDLOG_INFO(
          "Case: credential {} {} ({} by {} {} for '{}', {} file(s) "
          "verified{})",
          short_hash(r.credential_id),
          r.signature_ok ? std::format("signed by {}", r.key_id)
                         : std::string {"unsigned"},
          c.created_at,
          c.tool,
          c.version,
          c.author,
          r.files_verified,
          r.tables_deferred > 0
              ? std::format(", {} table(s) checked against the run manifest",
                            r.tables_deferred)
              : std::string {});
    } else {
      problems.insert(problems.end(), r.problems.begin(), r.problems.end());
    }
    if (r.tables_skipped > 0) {
      SPDLOG_INFO(
          "Case: {} data table hash(es) of {} not verified (security tier "
          "light; set {}=full or integrity_options.manifest=true to verify "
          "them)",
          r.tables_skipped,
          path,
          k_security_checks_env);
    }
    reports.push_back(std::move(r));
  }
  {
    const std::scoped_lock lock(m_mutex_);
    m_active_ = true;
    m_mode_ = mode;
    m_tables_ = tables;
    m_reports_ = std::move(reports);
  }
  if (auto r = conclude("activation", problems); !r) {
    return std::unexpected(std::move(r.error()));
  }
  return act;
}

std::expected<void, std::string> CaseCredentialGuard::check_options(
    std::string_view model_options_sha256)
{
  std::vector<std::string> problems;
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_active_) {
      return {};
    }
    for (const auto& r : m_reports_) {
      if (r.credential && !r.credential->model_options_sha256.empty()
          && r.credential->model_options_sha256 != model_options_sha256)
      {
        problems.push_back(std::format(
            "model options hash {} differs from the certified {} (a CLI "
            "/ --set override of a model option or a changed default; "
            "re-certify the case if the change is intended)",
            short_hash(model_options_sha256),
            short_hash(r.credential->model_options_sha256)));
      }
    }
  }
  return conclude("options", problems);
}

std::expected<void, std::string> CaseCredentialGuard::check_pre_solve(
    const std::vector<ManifestEntry>& entries)
{
  std::vector<std::string> problems;
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_active_ || m_tables_ != TableCheck::manifest) {
      return {};
    }
    std::set<std::string> certified;
    for (auto& r : m_reports_) {
      if (!r.credential) {
        continue;
      }
      const auto cred_dir = fs::path(absolute_normal(r.path)).parent_path();
      for (const auto& f : r.credential->inputs) {
        certified.insert(absolute_normal(cred_dir / f.path));
      }
      auto p = check_against_manifest(r, entries);
      problems.insert(problems.end(), p.begin(), p.end());
    }
    for (const auto& e : entries) {
      if ((e.role == manifest_role::input_table
           || e.role == manifest_role::aperture_table
           || e.role == manifest_role::pampl)
          && !certified.contains(e.abs_path))
      {
        problems.push_back(
            std::format("{} ({}) was read but no case credential certifies it",
                        e.path,
                        e.role));
      }
    }
  }
  return conclude("pre_solve", problems);
}

bool CaseCredentialGuard::pins_fingerprint() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_active_
      && std::ranges::any_of(
             m_reports_,
             [](const CaseVerifyReport& r)
             { return r.credential && !r.credential->cells.empty(); });
}

std::expected<void, std::string> CaseCredentialGuard::check_fingerprints(
    const std::vector<BuiltCell>& cells)
{
  std::vector<std::string> problems;
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_active_) {
      return {};
    }
    bool any = false;
    for (auto& r : m_reports_) {
      if (!r.credential || r.credential->cells.empty()) {
        continue;
      }
      any = true;
      const auto cred_dir = fs::path(absolute_normal(r.path)).parent_path();
      std::size_t unbuilt = 0;
      for (const auto& want : r.credential->cells) {
        const auto it = std::ranges::find_if(
            cells,
            [&](const BuiltCell& c)
            {
              return c.scene_uid == want.scene_uid
                  && c.phase_uid == want.phase_uid && c.fingerprint != nullptr
                  && !c.fingerprint->structural_hash.empty();
            });
        if (it == cells.end()) {
          ++unbuilt;
          continue;
        }
        auto diff = diff_fingerprint(want, *it->fingerprint, cred_dir);
        problems.insert(problems.end(),
                        std::make_move_iterator(diff.begin()),
                        std::make_move_iterator(diff.end()));
      }
      if (unbuilt > 0) {
        r.notes.push_back(std::format(
            "{} pinned LP fingerprint cell(s) were not built before the "
            "solve and are not compared",
            unbuilt));
        SPDLOG_INFO(
            "Case: {} pinned LP fingerprint cell(s) not built before "
            "the solve, not compared",
            unbuilt);
      }
    }
    if (!any) {
      return {};
    }
  }
  return conclude("fingerprint", problems);
}

std::expected<void, std::string> CaseCredentialGuard::check_cut(
    std::string_view path,
    std::string_view manifest_sha256,
    std::string_view payload_sha256)
{
  std::vector<std::string> problems;
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_active_) {
      return {};
    }
    bool restricted = false;
    bool allowed = false;
    for (const auto& r : m_reports_) {
      if (!r.credential || r.credential->cuts.empty()) {
        continue;
      }
      restricted = true;
      for (const auto& c : r.credential->cuts) {
        if (c.payload_sha256 == payload_sha256
            && (c.cut_manifest_id.empty()
                || c.cut_manifest_id == manifest_sha256))
        {
          allowed = true;
        }
      }
    }
    if (!restricted) {
      return {};
    }
    if (!allowed) {
      problems.push_back(std::format(
          "cut file {} (payload {}, manifest {}) is not one the case "
          "credential allows",
          path,
          short_hash(payload_sha256),
          manifest_sha256.empty() ? std::string {"none"}
                                  : short_hash(manifest_sha256)));
    }
  }
  return conclude("cuts", problems);
}

namespace
{

/// The pinned state of @p cred matching a cut-manifest state: same name
/// and attribute, and the same class when both name one.
[[nodiscard]] const CredentialState* pinned_state(const CaseCredential& cred,
                                                  const cuts::CutStateInfo& s)
{
  const auto it = std::ranges::find_if(
      cred.state_variables,
      [&](const CredentialState& p)
      {
        return p.name == s.name && p.attribute == s.attribute
            && (p.cls.empty() || s.cls.empty() || p.cls == s.cls);
      });
  return it == cred.state_variables.end() ? nullptr : &*it;
}

[[nodiscard]] bool no_unit(std::string_view unit) noexcept
{
  return unit.empty() || unit == "unknown";
}

void add_note(CaseVerifyReport& r, std::string note)
{
  if (!std::ranges::contains(r.notes, note)) {
    SPDLOG_INFO("Case: {}", note);
    r.notes.push_back(std::move(note));
  }
}

}  // namespace

std::expected<void, std::string> CaseCredentialGuard::check_cut_units(
    std::string_view path, const std::vector<cuts::CutStateInfo>* states)
{
  std::vector<std::string> problems;
  {
    const std::scoped_lock lock(m_mutex_);
    if (!m_active_) {
      return {};
    }
    for (auto& r : m_reports_) {
      if (!r.credential) {
        continue;
      }
      const auto& cred = *r.credential;
      if (!cred.has_state_variables) {
        add_note(r,
                 std::format("credential {} pins no state-variable units "
                             "(written before units were recorded): the "
                             "units of cut file {} are not checked against "
                             "it; re-certify the case to pin them",
                             r.path.string(),
                             path));
        continue;
      }
      if (states == nullptr) {
        add_note(r,
                 std::format("cut file {} has no manifest: its state units "
                             "are not checked against the credential",
                             path));
        continue;
      }
      for (const auto& s : *states) {
        const auto* pin = pinned_state(cred, s);
        if (pin == nullptr || no_unit(pin->unit)) {
          continue;
        }
        if (no_unit(s.unit)) {
          add_note(r,
                   std::format("cut file {}: state {} declares no unit (the "
                               "credential pins {})",
                               path,
                               s.header,
                               pin->unit));
          continue;
        }
        if (s.unit != pin->unit) {
          problems.push_back(std::format(
              "cut file {}: state {} ({}) is in {}, the case credential "
              "pins {}",
              path,
              s.header.empty() ? s.name : s.header,
              s.attribute,
              s.unit,
              pin->unit));
        }
      }
    }
  }
  return conclude("cut_units", problems);
}

}  // namespace gtopt::case_cred
