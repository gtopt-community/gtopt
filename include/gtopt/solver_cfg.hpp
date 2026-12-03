/**
 * @file      solver_cfg.hpp
 * @brief     Solver tuning-file loader: INI `.cfg` with named enum values
 * @date      2026-07-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Backend plugins accept a per-solver tuning file next to gtopt's
 * solver-agnostic ``solver_options.param_file`` (cases typically pin that to
 * ``solvers/cplex.prm``, so per-solver knobs live in SIBLING files).  This
 * header provides the shared loader so no plugin hand-rolls parsing:
 *
 *   1. ``<dir>/<solver>.cfg`` — preferred.  Standard INI via
 *      ``parse_ini_file`` (same dialect as ``.gtopt.conf``): ``key = value``
 *      pairs, ``#`` / ``;`` comment lines, optional ``[<solver>]`` section
 *      (sectionless keys are accepted too; section entries override them).
 *      Inline trailing comments after the value are stripped.
 *
 *   2. ``<dir>/<solver>.prm`` — legacy fallback (read only when no ``.cfg``
 *      exists).  Whitespace-separated ``<name> <value>`` lines with ``#`` /
 *      ``//`` comments — the historical cuopt.prm dialect.
 *
 * Values from EITHER file go through the same translation so tuning files
 * can say what they mean instead of memorising solver integer codes:
 *
 *   - Numbers pass through verbatim (full backward compatibility).
 *   - Keys registered with an @ref EnumEntry table (the project's named-enum
 *     framework, see enum_option.hpp) accept the entry names
 *     case-insensitively: ``method = concurrent`` → ``method 0``.
 *   - Any other ``true/false/on/off/yes/no`` value maps to ``1`` / ``0``.
 *   - A symbolic value that matches nothing is DROPPED with a warning that
 *     lists the expected names — never forwarded as garbage.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/config_file.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/solver_enums.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

/// One (key, value) tuning pair in file order — the order matters because
/// plugins apply the pairs sequentially and last-write wins.
using SolverCfgPairs = std::vector<std::pair<std::string, std::string>>;

/// Binds a tuning-file key to the EnumEntry table naming its integer codes.
/// The table's ``E`` is plain ``int`` because solver C APIs take raw integer
/// codes; the names come from the solver's documentation, with
/// ``is_alias`` entries for tolerated alternate spellings.
struct SolverCfgEnumKey
{
  std::string_view key;
  std::span<const EnumEntry<int>> entries;
};

namespace detail
{

/// True when `value` is fully consumed as a (possibly signed / fractional /
/// exponent) number — such values pass through untranslated.
[[nodiscard]] inline bool cfg_value_is_number(std::string_view value) noexcept
{
  if (value.empty()) {
    return false;
  }
  double parsed {};
  const auto* first = value.data();
  const auto* last =
      std::next(first, static_cast<std::ptrdiff_t>(value.size()));
  const auto [ptr, ec] = std::from_chars(first, last, parsed);
  return ec == std::errc {} && ptr == last;
}

/// Strip an inline trailing comment (``value  # note`` / ``; note`` /
/// ``// note``) plus surrounding whitespace.  Only a WHITESPACE-preceded
/// marker starts a comment, so values themselves can never be split (all
/// solver parameter values are single tokens).
[[nodiscard]] inline std::string_view cfg_strip_inline_comment(
    std::string_view value) noexcept
{
  for (std::size_t i = 0; i < value.size(); ++i) {
    const bool at_marker = value[i] == '#' || value[i] == ';'
        || (value[i] == '/' && i + 1 < value.size() && value[i + 1] == '/');
    if (at_marker && (i == 0 || value[i - 1] == ' ' || value[i - 1] == '\t')) {
      value = value.substr(0, i);
      break;
    }
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.remove_suffix(1);
  }
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  return value;
}

/// Generic boolean spellings accepted for any key without an enum table.
inline constexpr auto cfg_bool_entries = std::to_array<EnumEntry<int>>({
    {.name = "false", .value = 0},
    {.name = "true", .value = 1},
    {.name = "off", .value = 0, .is_alias = true},
    {.name = "on", .value = 1, .is_alias = true},
    {.name = "no", .value = 0, .is_alias = true},
    {.name = "yes", .value = 1, .is_alias = true},
});

/// Comma-joined non-alias names of `entries` for warning messages.
[[nodiscard]] inline std::string cfg_expected_names(
    std::span<const EnumEntry<int>> entries)
{
  std::string out;
  for (const auto& e : entries) {
    if (e.is_alias) {
      continue;
    }
    if (!out.empty()) {
      out += ", ";
    }
    out += e.name;
  }
  return out;
}

}  // namespace detail

/**
 * @brief Translate one tuning value into the solver's numeric code.
 *
 * Numbers pass through verbatim.  A key present in @p enum_keys accepts its
 * table's names (case-insensitive, aliases included); any other key accepts
 * the generic boolean spellings.  Returns @c std::nullopt — and logs a
 * warning naming the expected values — when the value is symbolic but
 * matches nothing; callers drop the pair.
 */
[[nodiscard]] inline std::optional<std::string> translate_solver_cfg_value(
    std::span<const SolverCfgEnumKey> enum_keys,
    std::string_view key,
    std::string_view value)
{
  if (detail::cfg_value_is_number(value)) {
    return std::string {value};
  }
  for (const auto& ek : enum_keys) {
    if (detail::ascii_iequals(ek.key, key)) {
      if (const auto found = enum_from_name<int>(ek.entries, value)) {
        return std::to_string(*found);
      }
      spdlog::warn(
          "solver cfg: invalid value '{}' for key '{}' (expected: {}) — "
          "entry dropped",
          value,
          key,
          detail::cfg_expected_names(ek.entries));
      return std::nullopt;
    }
  }
  if (const auto found =
          enum_from_name<int>(std::span {detail::cfg_bool_entries}, value))
  {
    return std::to_string(*found);
  }
  spdlog::warn(
      "solver cfg: non-numeric value '{}' for key '{}' is not a known "
      "name — entry dropped",
      value,
      key);
  return std::nullopt;
}

// ── Solver-parameter policy (opt-in) ───────────────────────

/// `$GTOPT_PLUGIN_TRUST`: `strict` turns on the production checks (see
/// docs/security.md); here it drops the solver parameters that name files
/// or remote servers (`k_solver_file_params`) from every parameter file.
inline constexpr std::string_view k_plugin_trust_env = "GTOPT_PLUGIN_TRUST";

/// `$GTOPT_SOLVER_PARAM_ALLOWLIST`: a file listing the solver parameter
/// names a parameter file may set (one per line, `#` comments,
/// case-insensitive).  When set, every other name is dropped, in any
/// trust mode.
inline constexpr std::string_view k_solver_param_allowlist_env =
    "GTOPT_SOLVER_PARAM_ALLOWLIST";

/// Parameters that make a solver read or write a file of its choosing, or
/// talk to a remote server.  Dropped under `GTOPT_PLUGIN_TRUST=strict`
/// unless an allow-list names them.
inline constexpr auto k_solver_file_params = std::to_array<std::string_view>({
    // HiGHS
    "log_file",
    "solution_file",
    "write_solution_to_file",
    "write_model_file",
    "write_model_to_file",
    "write_presolved_model_file",
    "write_presolved_model_to_file",
    "write_iis_model_file",
    "read_solution_file",
    "read_basis_file",
    "write_basis_file",
    // CPLEX (CPXgetparamnum also resolves the legacy CPX_PARAM_* names:
    // list every spelling, or the legacy one bypasses the deny list)
    "CPXPARAM_WorkDir",
    "CPXPARAM_Output_CloneLog",
    "CPXPARAM_MIP_Strategy_File",
    "CPX_PARAM_WORKDIR",
    "CPX_PARAM_CLONELOG",
    "CPX_PARAM_NODEFILEIND",
    // Gurobi
    "LogFile",
    "ResultFile",
    "NodefileDir",
    "SolFiles",
    "InputFile",
    "ComputeServer",
    "CSManager",
    "CloudHost",
    "WorkerPool",
    "TokenServer",
    // cuOpt
    "user_problem_file",
    // SCIP
    "visual/vbcfilename",
    "visual/bakfilename",
});

[[nodiscard]] inline bool cfg_iequals(std::string_view a,
                                      std::string_view b) noexcept
{
  return a.size() == b.size()
      && std::ranges::equal(a,
                            b,
                            [](char x, char y)
                            {
                              const auto lx = static_cast<unsigned char>(x);
                              const auto ly = static_cast<unsigned char>(y);
                              return std::tolower(lx) == std::tolower(ly);
                            });
}

/// Parse an allow-list text: one parameter name per line; blank lines and
/// `#` / `;` comments skipped; surrounding blanks trimmed.
[[nodiscard]] inline std::vector<std::string> parse_solver_param_allowlist(
    std::string_view text)
{
  std::vector<std::string> names;
  constexpr std::string_view ws = " \t\r";
  for (auto part : text | std::views::split('\n')) {
    std::string_view line {part.begin(), part.end()};
    const auto b = line.find_first_not_of(ws);
    if (b == std::string_view::npos || line[b] == '#' || line[b] == ';') {
      continue;
    }
    line = line.substr(b, line.find_last_not_of(ws) - b + 1);
    names.emplace_back(line);
  }
  return names;
}

/// What a parameter file may set in this process.
struct SolverParamPolicy
{
  bool strict {false};  ///< `$GTOPT_PLUGIN_TRUST=strict`
  /// Names from `$GTOPT_SOLVER_PARAM_ALLOWLIST` (nullopt when unset).
  std::optional<std::vector<std::string>> allowlist {};

  /// Policy from the environment.  An allow-list file that cannot be read
  /// allows nothing (fail closed) and logs an error.
  [[nodiscard]] static SolverParamPolicy from_env()
  {
    SolverParamPolicy pol;
    if (const auto* t = std::getenv(k_plugin_trust_env.data()); t != nullptr) {
      pol.strict = cfg_iequals(t, "strict");
    }
    const auto* f = std::getenv(k_solver_param_allowlist_env.data());
    if (f != nullptr && *f != '\0') {
      std::ifstream in {f};
      if (!in) {
        spdlog::error(
            "${}: cannot read '{}' — every solver parameter file entry is "
            "dropped",
            k_solver_param_allowlist_env,
            f);
        pol.allowlist = std::vector<std::string> {};
      } else {
        std::ostringstream buf;
        buf << in.rdbuf();
        pol.allowlist = parse_solver_param_allowlist(buf.str());
      }
    }
    return pol;
  }

  [[nodiscard]] bool active() const noexcept
  {
    return strict || allowlist.has_value();
  }

  /// Why @p name is refused, or "" when it is allowed.
  [[nodiscard]] std::string_view refusal(std::string_view name) const
  {
    if (allowlist) {
      return std::ranges::any_of(*allowlist,
                                 [&](const std::string& a)
                                 { return cfg_iequals(a, name); })
          ? std::string_view {}
          : std::string_view {"not in the solver parameter allow-list"};
    }
    if (strict
        && std::ranges::any_of(k_solver_file_params,
                               [&](std::string_view f)
                               { return cfg_iequals(f, name); }))
    {
      return "it names a file or server (GTOPT_PLUGIN_TRUST=strict)";
    }
    return {};
  }
};

/// The process policy, read once.
[[nodiscard]] inline const SolverParamPolicy& solver_param_policy()
{
  static const SolverParamPolicy policy = SolverParamPolicy::from_env();
  return policy;
}

/// Drop the pairs @p policy refuses, warning once per dropped entry.
[[nodiscard]] inline SolverCfgPairs filter_solver_params(
    SolverCfgPairs pairs,
    std::string_view source,
    const SolverParamPolicy& policy = solver_param_policy())
{
  if (!policy.active()) {
    return pairs;
  }
  std::erase_if(
      pairs,
      [&](const auto& kv)
      {
        const auto why = policy.refusal(kv.first);
        if (why.empty()) {
          return false;
        }
        spdlog::warn(
            "solver parameter '{}' in '{}' ignored: {}", kv.first, source, why);
        return true;
      });
  return pairs;
}

/**
 * @brief Load and translate a solver tuning file.
 *
 * Resolves ``<solver>.cfg`` (INI, preferred) then ``<solver>.prm`` (legacy)
 * as siblings of @p param_file — see the file header for both dialects.
 * Every value is routed through @ref translate_solver_cfg_value with
 * @p enum_keys, so ``.cfg`` and legacy ``.prm`` files both accept named
 * values.  Order is preserved: sectionless INI entries first, then the
 * ``[<solver>]`` section (so section entries win when a plugin applies the
 * pairs sequentially).
 *
 * @param param_file  gtopt's solver-agnostic parameter-file path (only its
 *                    parent directory is used); disengaged → empty result.
 * @param solver_name Basename stem: ``cuopt`` → ``cuopt.cfg`` / ``cuopt.prm``.
 * @param enum_keys   Per-key named-value tables (may be empty).
 */
[[nodiscard]] inline SolverCfgPairs load_solver_cfg(
    const std::optional<std::string>& param_file,
    std::string_view solver_name,
    std::span<const SolverCfgEnumKey> enum_keys)
{
  SolverCfgPairs pairs;
  if (!param_file.has_value() || param_file->empty()) {
    return pairs;
  }
  const auto dir = std::filesystem::path {*param_file}.parent_path();

  const auto push_translated =
      [&](const std::string& key, std::string_view raw_value)
  {
    const auto value = detail::cfg_strip_inline_comment(raw_value);
    if (value.empty()) {
      return;
    }
    if (auto translated = translate_solver_cfg_value(enum_keys, key, value)) {
      pairs.emplace_back(key, std::move(*translated));
    }
  };

  std::error_code ec;
  if (const auto cfg_path = dir / (std::string {solver_name} + ".cfg");
      std::filesystem::exists(cfg_path, ec) && !ec)
  {
    const auto ini = parse_ini_file(cfg_path);
    // Sectionless entries first, the solver's own section second — the
    // plugin applies pairs in order, so section entries override.
    for (const auto& section : {std::string {}, std::string {solver_name}}) {
      if (const auto it = ini.find(section); it != ini.end()) {
        for (const auto& [key, value] : it->second) {
          push_translated(key, value);
        }
      }
    }
    return pairs;
  }

  const auto prm_path = dir / (std::string {solver_name} + ".prm");
  if (!std::filesystem::exists(prm_path, ec) || ec) {
    return pairs;
  }
  std::ifstream prm {prm_path};
  std::string line;
  while (std::getline(prm, line)) {
    const auto first = line.find_first_not_of(" \t\r\n");
    if (first == std::string::npos || line[first] == '#' || line[first] == ';'
        || line.compare(first, 2, "//") == 0)
    {
      continue;
    }
    // Legacy dialect: ``<name> <value>``; tolerate ``<name> = <value>`` too
    // so files can migrate content before being renamed to ``.cfg``.
    std::istringstream iss {line.substr(first)};
    std::string name;
    std::string value;
    if (iss >> name >> value) {
      if (value == "=" && !(iss >> value)) {
        continue;
      }
      push_translated(name, value);
    }
  }
  return pairs;
}

/**
 * @brief Once-per-process cached @ref load_solver_cfg.
 *
 * The cuOpt plugin consults its tuning file on every solve; the file is
 * read (and its warnings logged) only the first time a given
 * (directory, solver) pair is requested.  Edits to the file during a run
 * are not picked up — tuning files are run inputs, not live controls.
 */
[[nodiscard]] inline SolverCfgPairs load_solver_cfg_cached(
    const std::optional<std::string>& param_file,
    std::string_view solver_name,
    std::span<const SolverCfgEnumKey> enum_keys)
{
  if (!param_file.has_value() || param_file->empty()) {
    return {};
  }
  static std::mutex mutex;
  static std::map<std::string, SolverCfgPairs, std::less<>> cache;
  auto key = (std::filesystem::path {*param_file}.parent_path()
              / std::string {solver_name})
                 .string();
  const std::scoped_lock lock {mutex};
  auto it = cache.find(key);
  if (it == cache.end()) {
    it = cache
             .emplace(std::move(key),
                      filter_solver_params(
                          load_solver_cfg(param_file, solver_name, enum_keys),
                          *param_file))
             .first;
  }
  return it->second;
}

/**
 * @brief Parse a solver-NATIVE parameter file into (name, value) pairs.
 *
 * Accepts the line formats of the native parameter files gtopt ships next
 * to a case (``solvers/``): CPLEX ``.prm`` (``CPXPARAM_Name  value``, with
 * the ``CPLEX Parameter File Version …`` header line skipped), Gurobi /
 * MindOpt ``.prm`` (``Name value``) and HiGHS ``.opts`` (``name = value``).
 * Blank lines and ``#`` / ``;`` / ``//`` comment lines are skipped.  The
 * value is the rest of the line, trimmed, with one pair of surrounding
 * double quotes removed (CPLEX writes string parameters quoted).  Values are
 * NOT translated — the plugin applies them with its typed setters.
 *
 * @return the pairs in file order, or @c std::nullopt when the file cannot
 *         be opened.
 */
[[nodiscard]] inline std::optional<SolverCfgPairs> parse_solver_param_file(
    const std::filesystem::path& path)
{
  std::ifstream in {path};
  if (!in) {
    return std::nullopt;
  }
  constexpr std::string_view ws = " \t\r\n";
  SolverCfgPairs pairs;
  std::string line;
  while (std::getline(in, line)) {
    std::string_view rest {line};
    const auto first = rest.find_first_not_of(ws);
    if (first == std::string_view::npos) {
      continue;
    }
    rest.remove_prefix(first);
    if (rest.front() == '#' || rest.front() == ';' || rest.starts_with("//")
        || rest.starts_with("CPLEX Parameter File"))
    {
      continue;
    }
    const auto name_end = rest.find_first_of(" \t=");
    if (name_end == std::string_view::npos) {
      continue;  // a name without a value
    }
    const auto name = rest.substr(0, name_end);
    rest.remove_prefix(name_end);
    const auto vstart = rest.find_first_not_of(" \t");
    if (vstart != std::string_view::npos && rest[vstart] == '=') {
      rest.remove_prefix(vstart + 1);
    }
    const auto b = rest.find_first_not_of(ws);
    if (b == std::string_view::npos) {
      continue;
    }
    auto value = rest.substr(b, rest.find_last_not_of(ws) - b + 1);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
      value = value.substr(1, value.size() - 2);
    }
    pairs.emplace_back(std::string {name}, std::string {value});
  }
  return pairs;
}

/**
 * @brief Once-per-process cached @ref parse_solver_param_file.
 *
 * Thread-safe.  Returns the file's pairs, or @c nullptr when the file cannot
 * be read; the pointer stays valid for the life of the process (map nodes
 * are never erased).  A missing file is cached too, so a hot path never
 * even re-stats it.  Plugins use this instead of the solvers' own file
 * readers (``CPXreadcopyparam``, ``GRBreadparams``, ``Highs::readOptions``,
 * ``MDOreadparams``), which hit the disk on every call — once per new env /
 * clone / warm-start solve.
 */
[[nodiscard]] inline const SolverCfgPairs* cached_solver_param_file(
    const std::filesystem::path& path)
{
  static std::mutex mutex;
  static std::map<std::string, std::optional<SolverCfgPairs>, std::less<>>
      cache;
  const std::scoped_lock lock {mutex};
  auto it = cache.find(path.string());
  if (it == cache.end()) {
    auto pairs = parse_solver_param_file(path);
    if (pairs) {
      pairs = filter_solver_params(std::move(*pairs), path.string());
    }
    it = cache.emplace(path.string(), std::move(pairs)).first;
  }
  return it->second.has_value() ? &*it->second : nullptr;
}

/**
 * @brief Cached pairs of a sibling file next to @p param_file.
 *
 * Resolves ``<dir of param_file>/<sibling_name>`` (e.g.
 * ``cplex_warmstart.prm``, ``highs_warmstart.opts``) through
 * @ref cached_solver_param_file.  Returns @c nullptr when @p param_file is
 * unset/empty or the sibling does not exist.
 */
[[nodiscard]] inline const SolverCfgPairs* cached_sibling_param_file(
    const std::optional<std::string>& param_file, std::string_view sibling_name)
{
  if (!param_file.has_value() || param_file->empty()) {
    return nullptr;
  }
  return cached_solver_param_file(
      std::filesystem::path {*param_file}.parent_path()
      / std::string {sibling_name});
}

/**
 * @brief Simplex method a warm-start param file pins, if it pins one.
 *
 * A ``<solver>_warmstart`` sibling is applied LAST on every warm
 * (advanced-basis) solve, after the typed `SolverOptions`, so a method key
 * in it overrides the warm method the backends derive from the typed
 * `algorithm` (dual -> dual simplex, otherwise primal simplex).  Recognised
 * keys: CPLEX ``CPXPARAM_LPMethod`` / ``CPX_PARAM_LPMETHOD`` (1 primal,
 * 2 dual), Gurobi / MindOpt ``Method`` (0 primal, 1 dual), HiGHS
 * ``simplex_strategy`` (4 primal, 1-3 dual).  Any other value of the key is
 * reported as @c LPAlgo::default_algo (a non-simplex or automatic choice).
 *
 * @return the pinned method and the key/value that pins it, or
 *         @c std::nullopt when the file pins no method (the last occurrence
 *         wins, as when the backend applies the pairs in order).
 */
struct WarmStartMethodPin
{
  LPAlgo method {LPAlgo::default_algo};
  std::string key {};
  std::string value {};
};

[[nodiscard]] inline std::optional<WarmStartMethodPin> warm_start_method_pin(
    std::string_view solver, const SolverCfgPairs& pairs)
{
  std::optional<WarmStartMethodPin> pin;
  for (const auto& [name, value] : pairs) {
    int code = 0;
    const auto* const first = value.data();
    const auto* const last =
        std::next(first, static_cast<std::ptrdiff_t>(value.size()));
    const auto [ptr, ec] = std::from_chars(first, last, code);
    const bool numeric = ec == std::errc {} && ptr == last;
    LPAlgo method = LPAlgo::default_algo;
    if (detail::ascii_iequals(solver, "cplex")) {
      if (!detail::ascii_iequals(name, "CPXPARAM_LPMethod")
          && !detail::ascii_iequals(name, "CPX_PARAM_LPMETHOD"))
      {
        continue;
      }
      if (numeric && code == 1) {
        method = LPAlgo::primal;
      } else if (numeric && code == 2) {
        method = LPAlgo::dual;
      }
    } else if (detail::ascii_iequals(solver, "gurobi")
               || detail::ascii_iequals(solver, "mindopt"))
    {
      if (!detail::ascii_iequals(name, "Method")) {
        continue;
      }
      if (numeric && code == 0) {
        method = LPAlgo::primal;
      } else if (numeric && code == 1) {
        method = LPAlgo::dual;
      }
    } else if (detail::ascii_iequals(solver, "highs")) {
      if (!detail::ascii_iequals(name, "simplex_strategy")) {
        continue;
      }
      if (numeric && code == 4) {
        method = LPAlgo::primal;
      } else if (numeric && code >= 1 && code <= 3) {
        method = LPAlgo::dual;
      }
    } else {
      return std::nullopt;
    }
    pin = WarmStartMethodPin {
        .method = method,
        .key = name,
        .value = value,
    };
  }
  return pin;
}

/**
 * @brief Conflict between a warm-start file's method pin and the typed
 *        `algorithm`, as a warning text.
 *
 * Only a typed ``primal`` / ``dual`` algorithm can conflict: with
 * ``default`` / ``barrier`` the backends pick primal simplex for the warm
 * pass themselves, so a method in the warm-start file is the user's own
 * choice there, not an override.
 *
 * @return the warning text, or @c std::nullopt when there is no conflict.
 */
[[nodiscard]] inline std::optional<std::string> warm_start_method_conflict(
    std::string_view solver,
    const SolverCfgPairs& pairs,
    LPAlgo algorithm,
    std::string_view file_label)
{
  if (algorithm != LPAlgo::primal && algorithm != LPAlgo::dual) {
    return std::nullopt;
  }
  const auto pin = warm_start_method_pin(solver, pairs);
  if (!pin.has_value() || pin->method == algorithm) {
    return std::nullopt;
  }
  const auto pinned = pin->method == LPAlgo::default_algo
      ? std::string {"a non-simplex / automatic method"}
      : std::format("{} simplex", enum_name(pin->method));
  return std::format(
      "{}: warm-start file '{}' sets {} = {} ({}), which overrides the typed "
      "algorithm = {} on every warm (advanced-basis) solve; drop the key so "
      "the typed algorithm chooses the warm simplex method",
      solver,
      file_label,
      pin->key,
      pin->value,
      pinned,
      enum_name(algorithm));
}

/**
 * @brief Log @ref warm_start_method_conflict once per (solver, file,
 *        algorithm) — warm solves are a hot path.
 */
inline void warn_warm_start_method_conflict_once(std::string_view solver,
                                                 const SolverCfgPairs& pairs,
                                                 LPAlgo algorithm,
                                                 std::string_view file_label)
{
  if (algorithm != LPAlgo::primal && algorithm != LPAlgo::dual) {
    return;
  }
  static std::mutex mutex;
  static std::set<std::string, std::less<>> seen;
  auto key =
      std::format("{}|{}|{}", solver, file_label, static_cast<int>(algorithm));
  {
    const std::scoped_lock lock {mutex};
    if (!seen.insert(std::move(key)).second) {
      return;
    }
  }
  if (const auto msg =
          warm_start_method_conflict(solver, pairs, algorithm, file_label))
  {
    spdlog::warn("{}", *msg);
  }
}

}  // namespace gtopt
