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
#include <gtopt/logging.hpp>
#include <gtopt/solver_enums.hpp>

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
  // The one key whose value is a path.  `filter_solver_params` drops it from
  // case-supplied files (it is in `k_solver_file_params`).
  if (detail::ascii_iequals(key, "crossover_highs_library")) {
    if (std::filesystem::path {value}.is_absolute()) {
      return std::string {value};
    }
    SPDLOG_WARN(
        "solver cfg: '{}' for key '{}' is not an absolute path — "
        "entry dropped",
        value,
        key);
    return std::nullopt;
  }
  for (const auto& ek : enum_keys) {
    if (detail::ascii_iequals(ek.key, key)) {
      if (const auto found = enum_from_name<int>(ek.entries, value)) {
        return std::to_string(*found);
      }
      SPDLOG_WARN(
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
  SPDLOG_WARN(
      "solver cfg: non-numeric value '{}' for key '{}' is not a known "
      "name — entry dropped",
      value,
      key);
  return std::nullopt;
}

// ── Solver-parameter policy ────────────────────────────────

/// `$GTOPT_PLUGIN_TRUST`, read here for the SOLVER-PARAMETER side (plugin
/// loading reads the same variable for its own checks, see
/// plugin_integrity.hpp — `permissive` maps to `standard` there):
///
/// - `strict` — drop `k_solver_file_params` (names of files or remote
///   servers) from EVERY parameter file, whatever its source (production,
///   see docs/security.md).
/// - `permissive` — drop nothing: the behaviour before this hardening;
///   the explicit escape hatch for a deployment whose OWN parameter files
///   legitimately set `log_file` and friends.
/// - unset / `standard` / `default` (the default mode) — drop
///   `k_solver_file_params` only from CASE-SUPPLIED parameter files: the
///   ones resolved against the case `input_directory`, including an
///   auto-discovered `<input_directory>/solvers/<solver>.prm`.  A case
///   must not make the solver open files of its choosing (HiGHS opens
///   `log_file` at set-option time; `read_basis_file` is read back in
///   run()), but operator-supplied files (absolute paths, the
///   working-directory fallback) keep working unchanged.
inline constexpr std::string_view k_plugin_trust_env = "GTOPT_PLUGIN_TRUST";

/// `$GTOPT_SOLVER_PARAM_ALLOWLIST`: a file listing the solver parameter
/// names a parameter file may set (one per line, `#` comments,
/// case-insensitive).  When set, every other name is dropped, in any
/// trust mode.
inline constexpr std::string_view k_solver_param_allowlist_env =
    "GTOPT_SOLVER_PARAM_ALLOWLIST";

/// `$GTOPT_CASE_SOLVER_PARAM_DIRS`: gtopt-internal record of the
/// absolute directories whose solver parameter files are case data
/// (resolved against the case `input_directory`), as a
/// `:`-separated list (`;` on Windows).  Planning-option resolution
/// writes it; the solver plugins read it through
/// @ref is_case_supplied_solver_param_file to apply the default-mode
/// case filter.  The env var is the channel because the policy state
/// must cross the host -> plugin boundary, where each plugin .so holds
/// its own copy of this header (exactly like @ref solver_param_policy).
/// It is not a user setting: `$GTOPT_PLUGIN_TRUST=permissive` and
/// `--solver-param-allowlist` are the supported overrides.
///
/// Two special entries: @ref k_case_solver_param_all (`*`) makes every
/// directory case data (written under a path sandbox, so a parameter file
/// that was never resolved stays restricted), and `!<dir>` exempts one
/// operator directory from that `*`.  A plain `<dir>` entry always wins
/// over `!<dir>`.
inline constexpr std::string_view k_case_solver_param_dirs_env =
    "GTOPT_CASE_SOLVER_PARAM_DIRS";

/// `$GTOPT_CASE_SOLVER_PARAM_DIRS` entry: every directory is case data.
inline constexpr std::string_view k_case_solver_param_all = "*";
/// `$GTOPT_CASE_SOLVER_PARAM_DIRS` prefix of an operator directory.
inline constexpr char k_operator_solver_param_mark = '!';

/// Parameters that make a solver read or write a file of its choosing, or
/// talk to a remote server.  Under `GTOPT_PLUGIN_TRUST=strict` they are
/// dropped from every parameter file; in the default mode only from
/// case-supplied ones (see @ref SolverParamPolicy).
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
    "mip_improving_solution_file",
    "mip_debug_solution_file",
    "write_matrix_image",
    "write_hessian_image",
    // CPLEX (CPXgetparamnum also resolves the legacy CPX_PARAM_* names:
    // list every spelling, or the legacy one bypasses the deny list)
    "CPXPARAM_WorkDir",
    "CPXPARAM_Output_CloneLog",
    "CPXPARAM_Output_IntSolFilePrefix",
    "CPXPARAM_MIP_Strategy_File",
    "CPXPARAM_Record",
    "CPX_PARAM_WORKDIR",
    "CPX_PARAM_CLONELOG",
    "CPX_PARAM_INTSOLFILEPREFIX",
    "CPX_PARAM_NODEFILEIND",
    "CPX_PARAM_RECORD",
    // Gurobi (LogFile and ResultFile are MindOpt names too)
    "LogFile",
    "ResultFile",
    "NodefileDir",
    "SolFiles",
    "InputFile",
    "Record",
    "ComputeServer",
    "ServerPassword",
    "CSManager",
    "CSRouter",
    "CSGroup",
    "CSAuthToken",
    "CSAPIAccessID",
    "CSAPISecret",
    "CSTLSInsecure",
    "CloudHost",
    "CloudPool",
    "CloudAccessID",
    "CloudSecretKey",
    "WorkerPool",
    "WorkerPassword",
    "TokenServer",
    "WLSAccessID",
    "WLSSecret",
    "WLSToken",
    "WLSProxy",
    "WLSConfig",
    // cuOpt (its log_file / solution_file are covered by the HiGHS names;
    // presolve_file writes the presolved model, cuOpt >= 26.08)
    "user_problem_file",
    "presolve_file",
    // cuOpt: a shared library it loads (code, not only a file)
    "crossover_highs_library",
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

/// Same solver parameter name for the deny list: case and underscores are
/// ignored.  Gurobi ignores both (`GRBsetparam` takes `Log_File` for
/// `LogFile`, checked with Gurobi 12.0.3), so a plain case-insensitive
/// match would let that spelling through.
[[nodiscard]] inline bool same_solver_param_name(std::string_view a,
                                                 std::string_view b) noexcept
{
  while (true) {
    while (!a.empty() && a.front() == '_') {
      a.remove_prefix(1);
    }
    while (!b.empty() && b.front() == '_') {
      b.remove_prefix(1);
    }
    if (a.empty() || b.empty()) {
      return a.empty() && b.empty();
    }
    if (std::tolower(static_cast<unsigned char>(a.front()))
        != std::tolower(static_cast<unsigned char>(b.front())))
    {
      return false;
    }
    a.remove_prefix(1);
    b.remove_prefix(1);
  }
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
  bool permissive {false};  ///< `$GTOPT_PLUGIN_TRUST=permissive`
  /// Names from `$GTOPT_SOLVER_PARAM_ALLOWLIST` (nullopt when unset).
  std::optional<std::vector<std::string>> allowlist {};

  /// Policy from the environment.  `$GTOPT_PLUGIN_TRUST`: `strict` refuses
  /// file/server parameters in every parameter file, `permissive` refuses
  /// nothing; unset or any other value (e.g. `standard`) selects the
  /// default mode — file/server parameters refused only in case-supplied
  /// parameter files.  An allow-list file that cannot be read allows
  /// nothing (fail closed) and logs an error.
  [[nodiscard]] static SolverParamPolicy from_env()
  {
    SolverParamPolicy pol;
    if (const auto* t = std::getenv(k_plugin_trust_env.data());
        t != nullptr && *t != '\0')
    {
      pol.strict = cfg_iequals(t, "strict");
      pol.permissive = !pol.strict && cfg_iequals(t, "permissive");
    }
    const auto* f = std::getenv(k_solver_param_allowlist_env.data());
    if (f != nullptr && *f != '\0') {
      // The allow-list is a small text file; the cap stops a
      // pathological ${GTOPT_SOLVER_PARAM_ALLOWLIST} target.
      constexpr std::uintmax_t max_allowlist_bytes = std::uintmax_t {1} << 20;
      std::error_code fsec;
      const auto fsize = std::filesystem::file_size(f, fsec);
      if (!fsec && fsize > max_allowlist_bytes) {
        SPDLOG_ERROR(
            "${}={} is {} bytes, over the {}-byte limit — every solver "
            "parameter file entry is dropped",
            k_solver_param_allowlist_env,
            f,
            fsize,
            max_allowlist_bytes);
        pol.allowlist = std::vector<std::string> {};
      } else {
        std::ifstream in {f};
        if (!in) {
          SPDLOG_ERROR(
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
    }
    return pol;
  }

  /// May any entry be dropped from a parameter file that @p case_supplied
  /// identifies as case data?  The default mode restricts only those;
  /// `strict` and an allow-list restrict every file.
  [[nodiscard]] bool active(bool case_supplied) const noexcept
  {
    return allowlist.has_value() || strict || (case_supplied && !permissive);
  }

  /// Why @p name is refused in a parameter file that @p case_supplied
  /// identifies as case data, or "" when it is allowed.
  [[nodiscard]] std::string_view refusal(std::string_view name,
                                         bool case_supplied) const
  {
    if (allowlist) {
      return std::ranges::any_of(*allowlist,
                                 [&](const std::string& a)
                                 { return cfg_iequals(a, name); })
          ? std::string_view {}
          : std::string_view {"not in the solver parameter allow-list"};
    }
    if ((strict || (case_supplied && !permissive))
        && std::ranges::any_of(k_solver_file_params,
                               [&](std::string_view f)
                               { return same_solver_param_name(f, name); }))
    {
      return strict
          ? std::string_view {"it names a file or server "
                              "(GTOPT_PLUGIN_TRUST=strict)"}
          : std::string_view {
                "it names a file or server (case-supplied parameter file; "
                "GTOPT_PLUGIN_TRUST=permissive or --solver-param-allowlist "
                "allows it)"};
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

#ifdef _WIN32
inline constexpr char k_env_list_separator =
    ';';  ///< list separator of
          ///< $GTOPT_CASE_SOLVER_PARAM_DIRS
#else
inline constexpr char k_env_list_separator = ':';
#endif

/// True when @p file lives in a directory recorded as case-supplied
/// (`$GTOPT_CASE_SOLVER_PARAM_DIRS`, written during planning-option
/// resolution for parameter files resolved against the case
/// `input_directory` — including the `<input_directory>/solvers/`
/// auto-discovery).  Both the parameter file itself and every sibling a
/// plugin derives from it (`highs_warmstart.opts`, `cuopt.cfg`, ...)
/// therefore share the parameter file's source classification.  With the
/// `*` entry (path sandbox) every file is case-supplied except those of an
/// operator directory (`!<dir>`) that no case file shares.
[[nodiscard]] inline bool is_case_supplied_solver_param_file(
    const std::filesystem::path& file)
{
  const auto* dirs = std::getenv(k_case_solver_param_dirs_env.data());
  if (dirs == nullptr || *dirs == '\0') {
    return false;
  }
  const auto parent = file.parent_path().lexically_normal().string();
  bool all = false;
  bool operator_dir = false;
  for (const auto part :
       std::string_view {dirs} | std::views::split(k_env_list_separator))
  {
    const std::string_view entry {part.begin(), part.end()};
    if (entry.empty()) {
      continue;
    }
    if (entry == parent) {
      return true;
    }
    if (entry == k_case_solver_param_all) {
      all = true;
    } else if (entry.front() == k_operator_solver_param_mark
               && entry.substr(1) == parent)
    {
      operator_dir = true;
    }
  }
  return all && !operator_dir;
}

/// Drop the pairs @p policy refuses, warning once per dropped entry.
/// @p case_supplied classifies the parameter file @p source names as case
/// data (see @ref is_case_supplied_solver_param_file): the default policy
/// mode restricts only those.
[[nodiscard]] inline SolverCfgPairs filter_solver_params(
    SolverCfgPairs pairs,
    std::string_view source,
    bool case_supplied,
    const SolverParamPolicy& policy = solver_param_policy())
{
  if (!policy.active(case_supplied)) {
    return pairs;
  }
  std::erase_if(
      pairs,
      [&](const auto& kv)
      {
        const auto why = policy.refusal(kv.first, case_supplied);
        if (why.empty()) {
          return false;
        }
        SPDLOG_WARN(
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
  // A solver parameter file is a small text file; the cap stops a
  // pathological config-dir file before the line loop.
  constexpr std::uintmax_t max_prm_bytes = std::uintmax_t {1} << 20;
  const auto prm_size = std::filesystem::file_size(prm_path, ec);
  if (ec || prm_size > max_prm_bytes) {
    SPDLOG_ERROR(
        "solver parameter file {} is unreadable or over the {}-byte limit",
        prm_path.string(),
        max_prm_bytes);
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
                          *param_file,
                          is_case_supplied_solver_param_file(
                              std::filesystem::path {*param_file})))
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
  // The file is line-parsed below; a file-size cap bounds both the whole
  // slurp and any single pathological line.
  constexpr std::uintmax_t max_param_file_bytes = std::uintmax_t {1} << 20;
  std::error_code fsec;
  const auto fsize = std::filesystem::file_size(path, fsec);
  if (!fsec && fsize > max_param_file_bytes) {
    SPDLOG_ERROR(
        "solver parameter file {} is {} bytes, over the {}-byte "
        "limit: ignored",
        path.string(),
        fsize,
        max_param_file_bytes);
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
      pairs = filter_solver_params(std::move(*pairs),
                                   path.string(),
                                   is_case_supplied_solver_param_file(path));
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
    SPDLOG_WARN("{}", *msg);
  }
}

/**
 * @brief The one-time note for `algorithm = automatic` on a backend that
 *        has no automatic / concurrent LP method (CLP / CBC, SCIP): the
 *        solve runs the backend's default method.  `nullopt` for any other
 *        algorithm.
 */
[[nodiscard]] inline std::optional<std::string> automatic_algo_unmapped_note(
    std::string_view solver, LPAlgo algorithm)
{
  if (algorithm != LPAlgo::automatic) {
    return std::nullopt;
  }
  return std::format(
      "{}: solver_options.algorithm = automatic: this solver has no "
      "automatic / concurrent LP method, it runs its default method",
      solver);
}

/**
 * @brief Log @ref automatic_algo_unmapped_note once per process and
 *        solver (INFO).  No-op for any algorithm other than `automatic`.
 */
inline void note_automatic_algo_unmapped_once(std::string_view solver,
                                              LPAlgo algorithm)
{
  const auto note = automatic_algo_unmapped_note(solver, algorithm);
  if (!note.has_value()) {
    return;
  }
  static std::mutex mutex;
  static std::set<std::string, std::less<>> seen;
  {
    const std::scoped_lock lock {mutex};
    if (!seen.emplace(solver).second) {
      return;
    }
  }
  SPDLOG_INFO("{}", *note);
}

/**
 * @brief The warning for `algorithm = barrier` on CLP / CBC: OSI solves
 *        and re-solves with the simplex, so the plugin runs the primal
 *        simplex, and `barrier_eps` has nothing to apply to.  `nullopt`
 *        for any other algorithm.
 */
[[nodiscard]] inline std::optional<std::string> osi_barrier_unmapped_note(
    std::string_view solver, LPAlgo algorithm)
{
  if (algorithm != LPAlgo::barrier) {
    return std::nullopt;
  }
  return std::format(
      "{}: solver_options.algorithm = barrier: gtopt cannot run the barrier "
      "of this solver, it runs the primal simplex; barrier_eps is ignored "
      "(set algorithm = dual or primal, or use HiGHS or CPLEX for a barrier)",
      solver);
}

/**
 * @brief Log @ref osi_barrier_unmapped_note once per process and solver
 *        (WARN).  No-op for any algorithm other than `barrier`.
 */
inline void warn_osi_barrier_unmapped_once(std::string_view solver,
                                           LPAlgo algorithm)
{
  const auto note = osi_barrier_unmapped_note(solver, algorithm);
  if (!note.has_value()) {
    return;
  }
  static std::mutex mutex;
  static std::set<std::string, std::less<>> seen;
  {
    const std::scoped_lock lock {mutex};
    if (!seen.emplace(solver).second) {
      return;
    }
  }
  SPDLOG_WARN("{}", *note);
}

/**
 * @brief Warn once per process and solver that the typed `dual_pricing`
 *        option is ignored by @p solver (only CPLEX and HiGHS map it).
 *        No-op when @p dual_pricing is unset.
 */
inline void warn_dual_pricing_ignored_once(
    std::string_view solver, std::optional<DualPricing> dual_pricing)
{
  if (!dual_pricing.has_value()) {
    return;
  }
  static std::mutex mutex;
  static std::set<std::string, std::less<>> seen;
  {
    const std::scoped_lock lock {mutex};
    if (!seen.emplace(solver).second) {
      return;
    }
  }
  SPDLOG_WARN(
      "{}: solver_options.dual_pricing = {} is ignored (mapped for CPLEX "
      "and HiGHS only; set the solver's own pricing rule through its "
      "param_file)",
      solver,
      enum_name(*dual_pricing));
}

/**
 * @brief The typed `SolverOptions` values the CPLEX backend writes AFTER
 *        the main ``.prm`` (``apply_options_to_env``).
 *
 * The main parameter file is the BASE; these typed fields are set on top of
 * it, so a ``.prm`` key for the same CPLEX parameter never takes effect when
 * the values differ.  ``presolve`` is a plain ``bool`` (default ``true``), so
 * ``CPX_PARAM_PREIND`` is ALWAYS written.  An unset ``algorithm`` reaches
 * CPLEX as ``barrier`` on every ``LinearInterface`` solve, monolithic
 * included (the backend's ``optimal_options()`` pins it, and the SDDP passes
 * resolve it the same way in ``apply_sddp_pass_defaults``), so a ``.prm``
 * ``LPMethod`` only survives a solve that calls the backend with
 * ``default_algo`` directly, outside ``LinearInterface``.
 * To run CPLEX's automatic method (``LPMethod 0``) set the typed
 * ``algorithm = automatic``: it is an explicit choice, so it survives the
 * backend-optimal barrier and the SDDP pass defaults, and it is written
 * after the ``.prm`` like every typed algorithm.
 */
struct CplexTypedParams
{
  LPAlgo algorithm {LPAlgo::default_algo};
  bool presolve {true};
  int threads {0};  ///< 0 = not written by the typed path
  int parallel_mode {-1};  ///< CPX_PARAM_PARALLELMODE, always written
  /// `crossover`: CPX_PARAM_SOLUTIONTYPE (2 for `none`, else 0) and
  /// CPX_PARAM_BARCROSSALG (1 primal, 2 dual, else 0), always written.
  CrossoverMode crossover {CrossoverMode::automatic};
};

/// One ``.prm`` key the typed path overrides (see
/// @ref cplex_param_file_overrides).
struct ParamFileOverride
{
  std::string key {};
  std::string value {};
  std::string typed {};  ///< the typed field and the value that wins
};

/**
 * @brief Main CPLEX ``.prm`` keys silently overridden by the typed options.
 *
 * Returns, in file order, every key of @p pairs that sets a CPLEX
 * parameter the backend writes again from @p typed with a DIFFERENT value:
 * ``LPMethod`` (when the typed algorithm is not ``default``),
 * ``Preprocessing_Presolve`` (always written), ``Threads`` (when typed
 * threads > 0) and ``Parallel`` (always written).  Both spellings are
 * recognised (``CPXPARAM_*`` and the legacy ``CPX_PARAM_*``).  An agreeing
 * value or a non-integer one is not reported.  ``SolutionType`` and
 * ``Barrier_Crossover`` (always written from the typed ``crossover``) are
 * reported too, so a ``.prm`` can never silently turn barrier crossover
 * back on (or off) behind the typed option.
 */
[[nodiscard]] inline std::vector<ParamFileOverride> cplex_param_file_overrides(
    const SolverCfgPairs& pairs, const CplexTypedParams& typed)
{
  const auto as_int = [](const std::string& text) -> std::optional<int>
  {
    int v = 0;
    const auto* const first = text.data();
    const auto* const last =
        std::next(first, static_cast<std::ptrdiff_t>(text.size()));
    const auto [ptr, ec] = std::from_chars(first, last, v);
    if (ec != std::errc {} || ptr != last) {
      return std::nullopt;
    }
    return v;
  };
  const auto is_key = [](std::string_view name,
                         std::string_view modern,
                         std::string_view legacy)
  {
    return detail::ascii_iequals(name, modern)
        || detail::ascii_iequals(name, legacy);
  };
  // CPLEX LPMethod codes of the typed algorithms (CPX_ALG_*).
  const auto lp_method_of = [](LPAlgo algo) -> std::optional<int>
  {
    switch (algo) {
      case LPAlgo::primal:
        return 1;
      case LPAlgo::dual:
        return 2;
      case LPAlgo::barrier:
        return 4;
      case LPAlgo::automatic:
        return 0;  // CPX_ALG_AUTOMATIC
      case LPAlgo::default_algo:
      case LPAlgo::last_algo:
        break;
    }
    return std::nullopt;
  };

  std::vector<ParamFileOverride> out;
  for (const auto& [name, value] : pairs) {
    const auto v = as_int(value);
    if (!v.has_value()) {
      continue;
    }
    std::optional<std::string> typed_text;
    if (is_key(name, "CPXPARAM_LPMethod", "CPX_PARAM_LPMETHOD")) {
      if (const auto code = lp_method_of(typed.algorithm);
          code.has_value() && *code != *v)
      {
        typed_text = std::format("algorithm = {}", enum_name(typed.algorithm));
      }
    } else if (is_key(
                   name, "CPXPARAM_Preprocessing_Presolve", "CPX_PARAM_PREIND"))
    {
      if ((*v != 0) != typed.presolve) {
        typed_text = std::format("presolve = {}", typed.presolve);
      }
    } else if (is_key(name, "CPXPARAM_Threads", "CPX_PARAM_THREADS")) {
      if (typed.threads > 0 && typed.threads != *v) {
        typed_text = std::format("threads = {}", typed.threads);
      }
    } else if (is_key(name, "CPXPARAM_Parallel", "CPX_PARAM_PARALLELMODE")) {
      if (typed.parallel_mode != *v) {
        typed_text =
            std::format("deterministic_parallel ({})", typed.parallel_mode);
      }
    } else if (is_key(name, "CPXPARAM_SolutionType", "CPX_PARAM_SOLUTIONTYPE"))
    {
      const int code = typed.crossover == CrossoverMode::none ? 2 : 0;
      if (code != *v) {
        typed_text = std::format("crossover = {}", enum_name(typed.crossover));
      }
    } else if (is_key(
                   name, "CPXPARAM_Barrier_Crossover", "CPX_PARAM_BARCROSSALG"))
    {
      int code = 0;
      if (typed.crossover == CrossoverMode::primal) {
        code = 1;
      } else if (typed.crossover == CrossoverMode::dual) {
        code = 2;
      }
      if (code != *v) {
        typed_text = std::format("crossover = {}", enum_name(typed.crossover));
      }
    }
    if (typed_text.has_value()) {
      out.push_back(ParamFileOverride {
          .key = name,
          .value = value,
          .typed = std::move(*typed_text),
      });
    }
  }
  return out;
}

/**
 * @brief Warn once per (file, key, typed value) about
 *        @ref cplex_param_file_overrides — env setup is a hot path.
 *
 * A ``.prm`` line the typed options override is dead configuration (for a
 * long time plp2gtopt's iterative ``cplex.prm`` pinned ``LPMethod 2`` and
 * ``Preprocessing_Presolve 0``, and neither ever reached an SDDP forward
 * solve); say so instead of letting the file look effective.
 */
inline void warn_cplex_param_file_overrides_once(std::string_view file_label,
                                                 const SolverCfgPairs& pairs,
                                                 const CplexTypedParams& typed)
{
  static std::mutex mutex;
  static std::set<std::string, std::less<>> seen;
  for (const auto& ov : cplex_param_file_overrides(pairs, typed)) {
    auto key = std::format("{}|{}|{}", file_label, ov.key, ov.typed);
    {
      const std::scoped_lock lock {mutex};
      if (!seen.insert(std::move(key)).second) {
        continue;
      }
    }
    SPDLOG_WARN(
        "cplex: parameter file '{}' sets {} = {}, but the typed solver option "
        "{} is applied after it and wins; that line has no effect (drop it, "
        "or set the typed option instead)",
        file_label,
        ov.key,
        ov.value,
        ov.typed);
  }
}

}  // namespace gtopt
