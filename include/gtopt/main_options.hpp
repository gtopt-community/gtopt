/**
 * @file      main_options.hpp
 * @brief     Application command-line option parsing and configuration
 * @date      Wed Feb 12 22:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides utility functions for parsing command-line options
 * using a modern C++ command-line parser, applying parsed options to Planning
 * configurations, and building LpMatrixOptions from command-line parameters.
 */

#pragma once

#include <array>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/cli_options.hpp>
#include <gtopt/config_file.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/hardware_info.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/memory_monitor.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/plugin_integrity.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

namespace po = cli;

/**
 * @brief Extract an optional value from a variables_map
 *
 * @tparam T The type of the value to extract
 * @param vm The variables map containing parsed options
 * @param name The name of the option to look up
 * @return std::optional<T> containing the value if present, std::nullopt
 * otherwise
 */
template<typename T>
[[nodiscard]] std::optional<T> get_opt(const po::variables_map& vm,
                                       const std::string& name)
{
  if (vm.contains(name)) {
    return vm[name].as<T>();
  }
  return std::nullopt;
}

/**
 * @brief Parse an LP algorithm value from a string (name or integer).
 *
 * Accepts either a numeric string ("0"–"4") or a case-sensitive algorithm
 * name ("default", "primal", "dual", "barrier", "automatic").  The name lookup
 * is driven by @c lp_algo_entries – the same compile-time table used for
 * logging – so the two are always in sync.  With C++26 P2996 static
 * reflection that table would itself be generated automatically from the
 * @c LPAlgo enum, making this function fully reflection-driven.
 *
 * @param s The string to parse.
 * @return The corresponding integer value for the algorithm.
 * @throws cli::parse_error on unrecognised input.
 */
[[nodiscard]] inline LPAlgo parse_lp_algorithm(std::string_view s)
{
  // Name-based lookup via the constexpr table in solver_enums.hpp.
  if (const auto algo = enum_from_name<LPAlgo>(s)) {
    return *algo;
  }
  // Numeric fallback: exactly one digit, "0"–"4"
  if (s.size() == 1 && std::isdigit(static_cast<unsigned char>(s.front())) != 0)
  {
    const int v = s.front() - '0';
    if (v >= 0 && v < std::to_underlying(LPAlgo::last_algo)) {
      return static_cast<LPAlgo>(v);
    }
  }
  throw cli::parse_error(
      std::format("invalid lp-algorithm value: '{}' "
                  "(expected 0-4 or default/primal/dual/barrier/automatic)",
                  s));
}

/**
 * @brief Parse an aperture-chunk-size value from a string.
 *
 * Accepts either a whole integer literal (`std::from_chars`; a leading
 * `+` allowed) or the
 * case-insensitive string @c "auto" — mapped to 0 ("unset"): under
 * @c aperture_chunk_mode = chunked that picks K via
 * @c compute_auto_aperture_chunk_size; with no mode it keeps the default
 * @c per_scene (see @c resolve_aperture_chunk).
 *
 * Used by both the boost::program_options CLI parse (where the flag
 * is declared as a @c std::string) and the INI-file parser (where the
 * value is read as a string from the section map).  Single source of
 * truth for the "auto" alias keeps the two parse paths in sync.
 *
 * @param s The string to parse.
 * @return The resolved integer, or @c std::nullopt on parse failure
 *         (e.g. an empty string or non-numeric non-"auto" input).
 */
[[nodiscard]] inline std::optional<int> parse_aperture_chunk_size(
    std::string_view s) noexcept
{
  if (s.empty()) {
    return std::nullopt;
  }
  std::string lower;
  lower.reserve(s.size());
  for (const char c : s) {
    lower.push_back(static_cast<char>(std::tolower(c)));
  }
  if (lower == "auto") {
    return 0;
  }
  // Strict integer parse: the WHOLE string, so "7auto" / "1.5" / "4 "
  // do not silently truncate to 7 / 1 / 4.
  try {
    return cli::parse_number_value<int>(s);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

/**
 * @brief Parse a memory size string into megabytes.
 *
 * Accepts a plain number (interpreted as MB) or a number with suffix:
 * "M"/"MB" for megabytes, "G"/"GB" for gigabytes, blanks allowed around
 * the number.  Examples: "4096", "300M", "5G", "1.5GB", "300 M".  The
 * number is a whole decimal literal (`std::from_chars`): `std::stod`
 * also took hexadecimal ("0x10M" = 16 MB).
 *
 * @param s The string to parse.
 * @param option The option it came from (`memory-limit`), named in the
 *        error message; empty for none.
 * @return Size in megabytes.
 * @throws cli::parse_error on unrecognised input.
 */
[[nodiscard]] inline double parse_memory_size(const std::string& s,
                                              std::string_view option = {})
{
  const auto bad = [&](std::string_view why)
  {
    return cli::parse_error(
        option.empty()
            ? std::format("invalid memory size: '{}' ({})", s, why)
            : std::format(
                  "invalid value '{}' for option '--{}' ({})", s, option, why));
  };
  std::string_view text {s};
  while (!text.empty() && text.front() == ' ') {
    text.remove_prefix(1);
  }
  if (text.empty()) {
    return 0.0;
  }
  if (text.size() > 1 && text.front() == '+' && text[1] != '-') {
    text.remove_prefix(1);
  }
  double value = 0.0;
  const auto* const first = std::to_address(text.begin());
  const auto* const last = std::to_address(text.end());
  const auto [ptr, ec] = std::from_chars(first, last, value);
  if (ec != std::errc {} || ptr == first) {
    throw bad("expected a number with an optional M/G suffix");
  }
  auto suffix = text.substr(static_cast<std::size_t>(ptr - first));
  while (!suffix.empty() && suffix.front() == ' ') {
    suffix.remove_prefix(1);
  }
  while (!suffix.empty() && suffix.back() == ' ') {
    suffix.remove_suffix(1);
  }
  if (suffix.empty() || suffix == "M" || suffix == "MB" || suffix == "m"
      || suffix == "mb")
  {
    return value;  // already in MB
  }
  if (suffix == "G" || suffix == "GB" || suffix == "g" || suffix == "gb") {
    return value * 1024.0;
  }
  throw bad(
      std::format("unknown suffix '{}': expected M, MB, G, or GB", suffix));
}

/**
 * @brief Check the string-typed CLI options that hold numbers.
 *
 * `--aperture-chunk-size`, `--memory-limit`, `--swap-limit`,
 * `--swap-growth` and `--algorithm` are declared as strings (an `auto`
 * alias, a unit suffix, a name) and were parsed only after the command
 * line was accepted: an invalid `--aperture-chunk-size 7x` was silently
 * dropped and the others failed as internal errors without the option
 * name.  Called with the parsed command line, it throws
 * `cli::parse_error` naming the option and the value, so the usual usage
 * error (exit 2, option table) results.
 */
inline void check_cli_string_numbers(const po::variables_map& vm)
{
  if (const auto s = get_opt<std::string>(vm, "aperture-chunk-size");
      s && !parse_aperture_chunk_size(*s))
  {
    throw cli::parse_error(
        std::format("invalid value '{}' for option '--aperture-chunk-size' "
                    "(expected auto or an integer)",
                    *s));
  }
  for (const auto* const name : {"memory-limit", "swap-limit", "swap-growth"}) {
    if (const auto s = get_opt<std::string>(vm, name)) {
      std::ignore = parse_memory_size(*s, name);
    }
  }
  if (const auto s = get_opt<std::string>(vm, "algorithm")) {
    try {
      std::ignore = parse_lp_algorithm(*s);
    } catch (const cli::parse_error&) {
      throw cli::parse_error(
          std::format("invalid value '{}' for option '--algorithm' (expected "
                      "0-4 or default/primal/dual/barrier/automatic)",
                      *s));
    }
  }
}

/// Deprecated flags: accepted, not listed by `--help`.  Each one gives
/// the warning of `warn_deprecated_cli_flags`, except `--sddp-cpu-factor`,
/// a silent alias of `--cpu-factor`.
inline constexpr std::array deprecated_cli_flags {
    std::string_view {"sddp-cpu-factor"},
    std::string_view {"input-directory"},
    std::string_view {"input-format"},
    std::string_view {"output-directory"},
    std::string_view {"output-format"},
    std::string_view {"output-compression"},
    std::string_view {"use-single-bus"},
    std::string_view {"use-kirchhoff"},
    std::string_view {"lp-debug"},
    std::string_view {"lp-error"},
    std::string_view {"lp-compression"},
    std::string_view {"lp-coeff-ratio"},
    std::string_view {"algorithm"},
    std::string_view {"threads"},
    std::string_view {"cut-directory"},
    std::string_view {"log-directory"},
    std::string_view {"sddp-max-iterations"},
    std::string_view {"sddp-min-iterations"},
    std::string_view {"sddp-convergence-tol"},
    std::string_view {"sddp-elastic-penalty"},
    std::string_view {"sddp-elastic-mode"},
};

/**
 * @brief Create the command-line options description for the gtopt application
 *
 * The flags of `deprecated_cli_flags` are parsed but hidden from the
 * printed list.
 *
 * @return po::options_description The options description containing all
 * supported options
 */
[[nodiscard]] inline po::options_description make_options_description()
{
  po::options_description desc("GTOpt options");
  desc.add_options()("help,h", "print this help message and exit")  //
      ("solvers", "list available LP solver backends and exit")  //
      ("list-linear-solvers",
       "list the sparse LU backends of the AC power flow "
       "(ac_check_linear_solver) and exit")  //
      ("check-solvers",
       po::value<std::string>().implicit_value(""),
       "run the LinearInterface test suite against all solvers, or a specific "
       "solver if a name is given (e.g. --check-solvers clp), then exit")  //
      ("solve-mps",
       po::value<std::string>(),
       "read an MPS file (.mps, .mps.gz or .mps.zst), solve it once with "
       "the --solver plugin (default: the priority default) and print the "
       "status and objective, then exit; honours --algorithm, --threads, "
       "--mip-gap and --time-limit (docs/solver-corpus.md)")  //
      ("list-dialects",
       po::value<std::string>().implicit_value(""),
       "list the entries in share/gtopt/naming_dialects.json (and the "
       "matching units from share/gtopt/unit_dialects.json) then exit.  "
       "Without an argument, dumps every (canonical, dialect, alias, "
       "unit) row.  With an argument, filters by that dialect name "
       "(e.g. --list-dialects plexos).")  //
      ("show-defaults",
       "print the built-in option defaults file this binary reads "
       "(<prefix>/share/gtopt/gtopt-defaults.conf: path, SHA-256, schema "
       "version) and every validated default, then exit")  //
      ("options-registry-json",
       "print the option registry as JSON (every option with a built-in "
       "default: section, key, JSON path, type, class cosmetic | "
       "numerical | model | security, default, range, enum choices, "
       "unit, doc), then exit")  //
      ("json-schema",
       po::value<std::string>().implicit_value(""),
       "dump the JSON Schema of the gtopt input model to stdout and "
       "exit.  Without an argument, dumps the full Planning scheme "
       "(options, simulation, system and every element type).  With an "
       "argument, selects the root type: options, or any element / "
       "option type by snake_case name (e.g. --json-schema gas_pipe).")  //
      ("solver",
       po::value<std::string>(),
       "LP/MIP solver backend: cplex, gurobi, highs, mindopt, cbc, clp "
       "(default: auto-detect by priority "
       "cplex > highs > mindopt > cbc > clp).  "
       "Use --solvers to list backends compiled into the current build.")
      //
      ("plugin-check",
       po::value<std::string>(),
       std::string(
           "what a failed solver-plugin integrity check does (build-id vs "
           "manifest, compiled vs runtime solver library version, "
           "LD_LIBRARY_PATH shadowing, another gtopt build): 'warning' "
           "(log and keep loading) or 'error' (refuse the plugin).  "
           "Overrides $GTOPT_PLUGIN_CHECK; ignored under --plugin-trust "
           "strict (always 'error').  Default: '")
           + std::string(to_string(k_default_plugin_check_mode))
           + "' (compiled in, CMake GTOPT_PLUGIN_CHECK_DEFAULT).")
      //
      ("plugin-trust",
       po::value<std::string>(),
       std::string(
           "solver-plugin trust mode: 'standard' (search $GTOPT_PLUGIN_DIR "
           "and the directories next to the executable) or 'strict' "
           "(production: load plugins only from the pinned directory, refuse "
           "plugin files not owned by root or this user or writable by "
           "group/others, drop solver parameters that name files; every "
           "failed plugin check is a hard error, exit code 2, and forces "
           "--plugin-check=error).  'permissive' (like 'standard' for plugin "
           "loading) also keeps file-naming solver parameters in CASE "
           "parameter files, which the default mode drops (see security.md, "
           "Solver parameter files).  "
           "Overrides $GTOPT_PLUGIN_TRUST.  Default: '")
           + std::string(to_string(k_default_plugin_trust_mode))
           + "' (CMake GTOPT_PLUGIN_TRUST_DEFAULT).")
      //
      ("security-checks",
       po::value<std::string>(),
       "security-check profile: 'full' (every integrity check, including "
       "the full-file SHA-256 of the solver plugins and libraries at every "
       "start), 'light' (only the cheap checks: build-id manifest, version "
       "pins, ownership, shadowing) or 'auto' (full for an installed gtopt, "
       "light in a build tree).  Overrides $GTOPT_SECURITY_CHECKS and "
       "options.integrity_options.security_checks.  Default: 'auto'")
      //
      ("verify-binary",
       "before the run, compare the gtopt binary and the solver plugins "
       "with the install manifest <prefix>/share/gtopt/install-manifest.json "
       "(SHA-256 of every file, release signature when present); a "
       "difference or a missing manifest stops the run (exit 2).  Same as "
       "$GTOPT_VERIFY_BINARY=1; always on with --security-checks full")
      //
      ("json-lenient",
       po::value<bool>().implicit_value(/*v=*/true),
       "skip the strict JSON input check (integer range, value types, "
       "number / literal / escape syntax, duplicate members, enum names) "
       "and parse planning / user-constraint JSON as before.  Same as "
       "GTOPT_JSON_LENIENT=1.  Default: strict")
      //
      ("allow-external-plugins",
       "closed by default: solver / NLP / sparse-LU plugins load only from "
       "this gtopt's own tree (<prefix>/lib/gtopt/plugins of an install, "
       "the plugin dirs of a build tree); a $GTOPT_PLUGIN_DIR outside it is "
       "ignored with a warning.  This flag (or "
       "GTOPT_ALLOW_EXTERNAL_PLUGINS=1) searches it anyway, with a "
       "warning.  No effect on a sealed gtopt or --plugin-trust strict")  //
      ("strict-loader",
       "refuse to run (exit 2) when LD_PRELOAD, LD_AUDIT or "
       "LD_LIBRARY_PATH is set (default: a warning for an installed gtopt, "
       "a debug log in a build tree).  Same as GTOPT_STRICT_LOADER=1")  //
      ("plugin-allowlist",
       po::value<std::string>(),
       "load only solver plugins whose SHA-256 is listed in this file "
       "(sha256sum format); overrides $GTOPT_PLUGIN_ALLOWLIST")  //
      ("solver-param-allowlist",
       po::value<std::string>(),
       "solver parameter files may set only the parameter names listed in "
       "this file (one per line); overrides $GTOPT_SOLVER_PARAM_ALLOWLIST")  //
      ("config",
       po::value<std::string>(),
       "read option defaults from this .gtopt.conf-style file instead of "
       "$GTOPT_CONFIG / ~/.gtopt.conf.  A .gtopt.conf in the current "
       "directory is only used when named here (e.g. --config "
       "./.gtopt.conf)")  //
      ("sandbox-root",
       po::value<std::string>(),
       "confine every file the case reads or writes (planning JSON, input "
       "tables, system/constraint/param files, cuts, basis, outputs, logs, "
       "dumps) beneath this directory; a path outside it, or escaping it "
       "through a symlink, is a hard error.  Overrides $GTOPT_SANDBOX_ROOT.  "
       "Default: no sandbox")  //
      ("sandbox-read-root",
       po::value<std::vector<std::string>>(),
       "extra read-only directory allowed under --sandbox-root (repeatable; "
       "$GTOPT_SANDBOX_READ_ROOTS, colon-separated)")  //
      ("sandbox-no-symlinks",
       "with --sandbox-root: refuse every symlink below the sandbox roots, "
       "even one that stays inside ($GTOPT_SANDBOX_NO_SYMLINKS=1)")  //
      ("verbose,v", "enable maximum log verbosity (trace level)")  //
      ("quiet,q",
       po::value<bool>().implicit_value(/*v=*/true),
       "suppress all log output to stdout")  //
      ("version,V", "print program version and exit")  //
      ("system-file,s",
       po::value<std::vector<std::string>>(),
       "planning file(s) (planning.json); may be a JSON file, a stem "
       "(without .json), or a directory name")  //
      ("set",
       po::value<std::vector<std::string>>(),
       "set any Planning option via dotted path (repeatable). "
       "Example: --set sddp_options.forward_solver_options.threads=8. "
       "Values are auto-typed (bool/int/double/string).  Precedence: "
       "CLI flag > --set (last wins) > planning JSON (last -s wins) > "
       ".gtopt.conf > built-in default")  //
      // ---- LP options ----
      ("lp-file,l",
       po::value<std::string>(),
       "write the assembled LP model to this file (stem; .lp or .mps "
       "extension added; a trailing .mps selects MPS output)")  //
      ("lp-format",
       po::value<std::string>(),
       "format of the --lp-file dump: lp (default) | mps")
      //
      ("lp-scales",
       po::value<std::string>().implicit_value("full"),
       "also write a JSON sidecar <lp-file stem>.scales.json next to each LP "
       "file written by --lp-file: 'summary' (objective scale, block and "
       "stage weights, numerical ranges; a few KB) or 'full' (default; adds "
       "the scaled columns and row scales needed to read the model in "
       "physical units); shorthand for --set lp_scales=<level>")  //
      ("matrix-eps,e",
       po::value<double>(),
       "epsilon threshold for treating LP matrix coefficients as zero")  //
      ("lp-only,c",
       po::value<bool>().implicit_value(/*v=*/true),
       "build all LP matrices then exit without solving (combine with -l to "
       "save them)")  //
      ("check-options",
       po::value<bool>().implicit_value(/*v=*/true),
       "resolve the options from every source (.gtopt.conf, planning JSON, "
       "--set, CLI flags), validate them and the planning, print the "
       "effective merged `options` block as JSON on stdout and exit "
       "(0 = valid, 2 = invalid) without building or solving any LP")  //
      ("list-ampl-options",
       po::value<bool>().implicit_value(/*v=*/true),
       "load the case (its PAMPL files included) and print every declared "
       "run-time option ampl.<module>.<param> (default, effective value "
       "after options.ampl and --set, domain, source, doc) and exit "
       "without building or solving any LP")  //
      // ---- debug / output helpers ----
      ("json-file,j",
       po::value<std::string>(),
       "write the merged planning JSON to this file")  //
      ("stats,S",
       po::value<bool>().implicit_value(/*v=*/true),
       "print LP coefficient statistics and system stats before/after solving")
      //
      ("trace-log,T",
       po::value<std::string>().implicit_value(""),
       "write SPDLOG_TRACE messages to this file (enables trace-level "
       "logging).  Pass `-T PATH` for an explicit path, or just `-T` to "
       "auto-name `<log_dir>/trace_<N>.log` matching the gtopt_<N>.log "
       "from the same run.  Without `-T` no trace file is written.")
      //
      ("redact-paths",
       po::value<bool>().implicit_value(/*v=*/true),
       "rewrite every absolute path in the log output (console, gtopt_N.log, "
       "trace log) to its last component, `/home/u/case/x.parquet` -> "
       "`.../x.parquet`, so shared or service logs do not reveal user names "
       "or directory layouts.  Off by default.")
      //
      ("async-logger",
       po::value<bool>().implicit_value(/*v=*/true),
       "enable (default) or disable the spdlog async logger wrapper.  "
       "Pass `--async-logger=false` (or `--no-async-logger` shorthand) "
       "to keep the synchronous default logger (same as "
       "`--log-async-policy sync`).  Async mode isolates solver threads "
       "from sink I/O via one bounded queue drained by one worker thread "
       "(overflow behaviour: `--log-async-policy`); sync mode takes a "
       "sink mutex on every log call from every thread.  Implicitly "
       "forced to false when `--trace-log`/`-T` is set, to guarantee "
       "every trace line lands on disk.")  //
      ("no-async-logger", "shorthand for `--async-logger=false`.")
      //
      ("log-async-policy",
       po::value<std::string>(),
       "what the async logger does when its queue (65536 lines) is full: "
       "`nonblocking` (default: no thread ever waits more than a few ms; "
       "lines below warn are dropped and counted, warnings / errors go "
       "to stderr instead), `block` (every line waits: CAN HANG the run "
       "when the log sink stalls), `overrun_oldest` (the oldest queued "
       "line is evicted, warnings included: the behaviour before "
       "2026-12) or `sync` (no queue, like `--no-async-logger`: a "
       "stalled sink stalls the logging thread).  Dropped lines and log "
       "errors are reported at the end of the run.")
      //
      ("log-flush-interval",
       po::value<double>(),
       "seconds between periodic flushes of the log file (gtopt_N.log) "
       "and the other log sinks, so a long run can be followed and a "
       "killed run keeps its log (default 5).  Also flushes at once on "
       "warnings / errors and at the phase boundaries (LP build done, "
       "solve start / end, write-out start / end).  `0` turns all of "
       "this off (the file then grows in stdio-buffer chunks).")
      //
      ("lp-dump-backward",
       po::value<std::string>(),
       "shim onto the unified LP-debug mechanism: directory to dump "
       "backward-pass tgt LPs (one .lp file per (iter, scene, phase)) "
       "immediately before each tgt_li.resolve(opts).  Equivalent to "
       "passing --lp-debug --set sddp_options.lp_debug_passes=backward "
       "--log-directory <dir> (any pre-existing lp_debug_passes that "
       "already mentions backward or all is preserved).  Captures the "
       "LP exactly as the solver sees it (post-update_lp_for_phase, "
       "post-apply_post_load_replay under compress).  Used to localise "
       "non-replayed mutations by diffing off vs compress dumps for "
       "the same (iter, scene, phase).  Also honoured as the env var "
       "GTOPT_DUMP_BACKWARD_LP.")
      //
      ("fcut-log",
       po::value<bool>().implicit_value(/*v=*/true),
       "write a PLP-style feasibility-cut debug log (gtopt_fcut.log in "
       "log_directory — the plpfact.log analogue): one record per SDDP "
       "forward-pass infeasibility event with the emitted cut coefficients, "
       "RHS, INSTALLED/HOLGURAS/FAIL outcome, and ROLLBACK events; "
       "shorthand for --set sddp_options.fcut_log=<bool> (default when "
       "flag is given without value: true)")
      //
      ("manifest",
       po::value<bool>().implicit_value(/*v=*/true),
       "write gtopt_manifest.json: SHA-256 of every input file, the "
       "binary and solver plugins, resolved options, argv and GTOPT_* "
       "environment; adds an audit block to solver_status.json and "
       "gtopt.manifest_id to Parquet outputs.  Shorthand for --set "
       "integrity_options.manifest=<bool> (verify with "
       "gtopt_check_fingerprint manifest verify)")
      //
      ("deterministic",
       po::value<bool>().implicit_value(/*v=*/true),
       "deterministic re-run mode for audits: one solver thread per LP, "
       "LP fingerprint level >= 3 (exact flat-LP hash) and the run "
       "manifest on; compare two runs with gtopt_check_fingerprint "
       "reproduce.  Shorthand for --set "
       "integrity_options.deterministic=<bool>")
      //
      ("policy",
       po::value<std::string>(),
       "signed run policy (JSON) the run must satisfy: its minisign "
       "signature FILE.minisig is verified against the trusted key "
       "(compiled in, or root-owned /etc/gtopt/policy.pub) before "
       "solving, and every rule is enforced; failures are fatal.  "
       "Shorthand for --set integrity_options.policy_file=FILE (see "
       "docs/security.md)")
      //
      ("input-verify",
       po::value<std::string>(),
       "verification of the input-case credential gtopt_case.cred.json "
       ": off, warn (default: log an unsigned, tampered or expired "
       "credential and continue) or strict (refuse it, and a case without "
       "one).  Shorthand for --set integrity_options.input_verify=MODE "
       "(see docs/case-credentials.md)")
      //
      ("output-cert",
       po::value<std::string>(),
       "output certificate gtopt_output.cert.json (on / off): hashes of "
       "every output, the input credential and hashes, code and solver "
       "identity, signed with integrity_options.output_sign_key or "
       "$GTOPT_OUTPUT_SIGN_KEY.  Off unless set, or implied by --manifest / "
       "--input-verify strict.  Shorthand for --set "
       "integrity_options.output_cert=on|off")
      //
      ("decrypt-key-file",
       po::value<std::string>(),
       "operator X25519 secret key file (gtopt-seal keygen; 0600, "
       "owner-only, no symlink) that opens sealed inputs (*.gtseal) in "
       "memory and enters confidential market mode.  Default "
       "$GTOPT_DECRYPT_KEY_FILE, else integrity_options.decrypt_key_file "
       "(see docs/security/encrypted-inputs.md)")
      //
      ("bidder-keys-dir",
       po::value<std::string>(),
       "directory of minisign public keys (*.pub) of the bidders and the "
       "operator: every sealed input must carry a valid signature "
       "<file>.gtseal.minisig from one of them "
       "(integrity_options.require_bidder_signature, default true)")
      //
      ("encrypt-outputs",
       po::value<bool>().implicit_value(true),
       "confidential mode: seal every output file to the operator key "
       "(and integrity_options.seal_recipients); read them with "
       "`gtopt-seal decrypt`.  Shorthand for --set "
       "integrity_options.encrypt_outputs=true")
      //
      ("sddp-num-apertures",
       po::value<int>(),
       "SDDP backward-pass apertures per phase: unset (default) = every "
       "aperture in the phase's list, 0 = none (deterministic Benders "
       "backward pass), N > 0 = the first N of each phase's list; "
       "shorthand for --set sddp_options.num_apertures=<n>")  //
      ("aperture-chunk-mode",
       po::value<std::string>(),
       "SDDP backward-pass aperture grouping: per_scene (default; all "
       "apertures of a scene solved in series on one LP clone with "
       "warm-start reuse), per_aperture (one task per aperture, fresh "
       "clone, cold solve), chunked (--aperture-chunk-size K apertures "
       "per task; K unset = auto formula); shorthand for --set "
       "sddp_options.aperture_chunk_mode=<name>")  //
      ("aperture-chunk-size",
       po::value<std::string>(),
       "K apertures per task for --aperture-chunk-mode chunked ('auto' "
       "or 0 = formula `A_max × S / (2 × cores)`).  Deprecated as a "
       "mode selector when --aperture-chunk-mode is not given: "
       "-1=per_scene, 1=per_aperture, K>1=chunked K")  //
      ("aperture-failure-dump",
       po::value<std::string>(),
       "save the LP of failed SDDP backward apertures to "
       "<log_directory>/aperture_failures/ (zstd + JSON sidecar): none, "
       "no_cut (default; apertures that left no valid cut: timed out, "
       "abandoned, non-optimal, infeasible without a feasibility cut), all "
       "(also proven-infeasible apertures) or timed_out (only apertures "
       "that hit the aperture timeout, rescued or not); shorthand for --set "
       "sddp_options.aperture_failure_dump=<name>")  //
      ("aperture-failure-dump-max",
       po::value<int>(),
       "cap of failed-aperture dumps per run (default 20); shorthand for "
       "--set sddp_options.aperture_failure_dump_max=<n>")  //
      ("aperture-rescue",
       po::value<std::string>(),
       "retry of an abandoned / non-optimal aperture solve: numerics "
       "(default; presolve off, numerical emphasis, other algorithm, "
       "within half the aperture timeout) or none (legacy cold barrier "
       "retry); shorthand for --set sddp_options.aperture_rescue=<name>")  //
      ("aperture-timeout-retry",
       po::value<std::string>(),
       "handling of an aperture solve that hit the aperture timeout: "
       "elastic (default; its elastic clone solved with barrier + "
       "crossover in a fresh aperture-timeout window: zero slack = value "
       "cut, positive slack = under-estimating value cut) or none "
       "(dropped); "
       "shorthand for --set sddp_options.aperture_timeout_retry=<name>")  //
      ("infeasibility-dump-after",
       po::value<int>(),
       "dump the LP, trial state and installed feasibility cuts of a "
       "(scene, phase[, aperture]) every N infeasibilities to "
       "<log_directory>/infeasibility_loops/ (-1 = auto, the default: N = "
       "ceil(infeasibility_dump_factor x state variables); 0 = off); "
       "shorthand for --set sddp_options.infeasibility_dump_after=<n>")  //
      ("hot-start",
       po::value<bool>().implicit_value(/*v=*/true),
       "SDDP hot start: load saved cuts (sddp_options.cuts_input_file, "
       "else the output cut directory).  Keeps a cut_recovery_mode set "
       "in the JSON / --set (keep | append | replace), else replace.  "
       "Implies cut-only recovery (recovery_mode = cuts) unless --recover "
       "is given; --hot-start --recover=false loads nothing")  //
      ("recover",
       po::value<bool>().implicit_value(/*v=*/true),
       "enable recovery from a previous SDDP run (loads cuts and state "
       "variables according to JSON recovery_mode; default: off)")  //
      ("memory-saving",
       po::value<std::string>(),
       "memory-saving (arg = off | compress, default compress for "
       "SDDP/cascade): sets the SDDP flat-LP release policy "
       "(sddp_options.low_memory_mode).  It never touches the solver's "
       "own memory mode (solver_options.memory_emphasis, e.g. CPLEX "
       "CPX_PARAM_MEMORYEMPHASIS), which stays a separate opt-in.  "
       "`compress` releases the solver and keeps a compressed flat LP "
       "— the best balance.  The legacy "
       "`rebuild` value is accepted as a back-compat alias for "
       "`compress`.  Overridden by direct JSON settings for either "
       "option.")  //
      ("memory-checksum",
       po::value<bool>().implicit_value(/*v=*/true),
       "integrity checksum of the in-memory LP snapshots (arg = on | off, "
       "default on): every compressed snapshot stores an XXH3-64 hash of "
       "its original bytes and a restore that does not match it stops the "
       "run instead of solving a corrupt LP "
       "(sddp_options.memory_checksum).  off = legacy unchecked buffers")  //
      // Deprecated alias for `--memory-saving` — hidden from help.
      ("low-memory",
       po::value<std::string>(),
       "")  //
      ("memory-limit",
       po::value<std::string>(),
       "process memory limit for work pool throttling "
       "(e.g. 4096, 300M, 5G)")  //
      ("memory-quota",
       po::value<double>(),
       "memory budget as a percentage of total host RAM "
       "(e.g. 30 → 30% of MemTotal, applied as --memory-limit). "
       "Overrides --memory-limit when both are given.")  //
      ("swap-limit",
       po::value<std::string>(),
       "work pool swap gate: throttle task dispatch while the process "
       "VmSwap is at/above this size AND still growing (e.g. 2048, 300M, "
       "5G; 0 = off; default 2048 MB).  A large but static VmSwap never "
       "throttles.  Shorthand for --set "
       "sddp_options.pool_max_process_swap_mb=<MB>.")  //
      ("swap-growth",
       po::value<std::string>(),
       "VmSwap growth per 5 s window that counts as active swapping for "
       "--swap-limit (e.g. 64, 256M; default 64 MB).  Shorthand for --set "
       "sddp_options.pool_swap_growth_mb=<MB>.")  //
      ("cpu-factor",
       po::value<double>(),
       "work pool thread over-commit factor (default: 4.0)")  //
      ("cpu-quota",
       po::value<double>(),
       "CPU budget as a percentage of physical cores (e.g. 30 → use "
       "30% of physical cores).  Shrinks physical_concurrency() once "
       "at startup so every work pool's max_threads scales down "
       "automatically.  Does not affect LP solver thread count.")  //
      ("write-out",
       po::value<std::string>(),
       "comma-separated list of output fields the solver should emit "
       "(default: all — primal solutions, row duals, and reduced costs).  "
       "Atoms: solution (alias: sol), dual, reduced_cost (aliases: cost, "
       "rcost, rc), all, none.  Example: --write-out sol,dual to skip "
       "reduced costs, or --write-out sol to skip duals as well.")  //
      ("signal-handling",
       po::value<std::string>(),
       "signal handling: graceful (default: SIGTERM / SIGINT / SIGHUP save "
       "cuts and outputs, then stop; SIGUSR1 checkpoint; SIGUSR2 status "
       "line; Ctrl-Z suspends) or os (operating-system defaults, no "
       "signal manager).  Also $GTOPT_SIGNAL_HANDLING")  //
      ("malloc-thp",
       po::value<bool>().implicit_value(/*v=*/true),
       "ask jemalloc for transparent huge pages "
       "(thp:always,metadata_thp:always in front of $MALLOC_CONF; the "
       "binary executes itself once more to apply it).  Fewer page "
       "faults and less kernel time for a larger resident set; default "
       "off.  Also $GTOPT_MALLOC_THP=1.  Linux + jemalloc builds only")  //
      ("build-mode",
       po::value<std::string>(),
       "LP build parallelism: serial, scene-parallel, full-parallel, "
       "direct-parallel (default: scene-parallel)")  //
      ("no-scale",
       po::value<bool>().implicit_value(/*v=*/true),
       "disable every automatic LP scaling / equilibration (forces "
       "model_options.scale_objective=1.0, scale_theta=1.0, "
       "auto_scale=false, and "
       "lp_matrix_options.equilibration_method=none).  Intended for "
       "debug / physical-unit validation of coefficients and RHS.  "
       "Overrides JSON values for the affected fields.")  //
      ("lp-reduction",
       po::value<bool>().implicit_value(/*v=*/true),
       "eliminate provably-zero LP columns/rows at the SOURCE element "
       "(generator pmax==pmin==0, reservoir zero extraction, "
       "reserve/inertia zero-ceiling provision, inertia zero requirement). "
       "Shorthand for `--set model_options.lp_reduction=true`.  DEFAULT "
       "OFF: the un-reduced LP is the honest model and CPLEX/Gurobi "
       "presolve reduces it equivalently.  Enable for weak-presolve "
       "backends (CLP / CBC / HiGHS) that benefit from the smaller LP up "
       "front.  Note: enabling it drops commitment u/v/w for pmax=0 units "
       "(no ancillary participation), which can shift the optimum "
       "slightly.")  //
      ("no-lp-reduction",
       po::value<bool>().implicit_value(/*v=*/true),
       "force-disable the SOURCE zero-column/row elimination (the default "
       "already-OFF behaviour) — useful to override a JSON file that sets "
       "`model_options.lp_reduction=true`.  Shorthand for "
       "`--set model_options.lp_reduction=false`.")  //
      ("allow-oversupply",
       po::value<bool>().implicit_value(/*v=*/true),
       "relax the per-bus power balance from `=` to `≥` (generation ≥ "
       "demand): over-generation is allowed and the surplus is discarded "
       "at zero cost (free disposal).  Reserve/inertia production is "
       "already `≥ requirement`.  Shorthand for "
       "`--set model_options.allow_oversupply=true`.  Note: changes the "
       "reported LMPs (over-supplied buses price at 0).")  //
      ("no-line-losses",
       po::value<bool>().implicit_value(/*v=*/true),
       "run without line losses on EVERY line: the global off beats the "
       "per-line `use_line_losses` / `line_losses_mode` values.  Shorthand "
       "for `--set model_options.use_line_losses=false --set "
       "model_options.line_losses_override=true`.")  //
      // `--no-presolve` and `--no-crossover` removed (2026-05-21):
      // too solver-specific for the top-level CLI surface.  The
      // generic `--set solver_options.presolve=false` and
      // `--set solver_options.crossover=false` still work for the
      // narrow set of users who actually need them.
      ("no-mip",
       po::value<bool>().implicit_value(/*v=*/true),
       "LP-relax every phase (all binary / integer variables become "
       "continuous).  Shorthand for "
       "`--set model_options.continuous_phases=all`.  Applied at LP "
       "assembly time via SimulationLP, so the relaxation is uniform "
       "across the monolithic, SDDP, and cascade methods.  Useful for "
       "quick LP-only smoke tests on cases that would otherwise solve a "
       "MIP (commitment, segment-based costs, etc.); the relaxation "
       "gives a lower bound on the true MIP optimum but loses on/off "
       "semantics.")
      //
      ("naming-dialect",
       po::value<std::string>(),
       "enforce a specific naming dialect for input + output.  On "
       "input: emits a once-per-alias warning when a JSON key matches "
       "an alias whose `dialect` tag in "
       "share/gtopt/naming_dialects.json differs from <name>.  On "
       "output: rewrites canonical keys to the dialect's aliases when "
       "emitting `planning.json` (parquet column rename is a follow-up).  "
       "Recognised values: gtopt, plp, sddp, plexos, pypsa, pandapower "
       "(see naming_dialects.json for the authoritative list).  "
       "Shorthand for --set model_options.naming_dialect=<name>.")
      //
      ("lp-label-style",
       po::value<std::string>(),
       "LP column / row label style: `compact` (default; element UID, "
       "the labels of earlier versions) or `extended` (ASCII-fied "
       "element name, e.g. `line_flowp_Jadresic220_II___MonteMina220_...`). "
       " Only affects rendered labels (--lp-file, --lp-debug, LP names); "
       "a run that writes none pays nothing.  Shorthand for --set "
       "model_options.lp_label_style=<style>.")
      //
      ("pricing-mode",
       po::value<std::string>(),
       "Post-MIP pricing method for unit-commitment runs: `fixed` "
       "(default; integers pinned at the MIP incumbent, LP re-solved), "
       "`relaxed` (LP relaxation of the full MIP, ~convex-hull pricing) "
       "or `fast_start` (fast-start units' commitment relaxed to [0,1], "
       "the rest pinned).  The dispatch is always the MIP solution; only "
       "the duals (LMPs) change.  A failed pricing LP falls back to "
       "`fixed` (recorded in pricing.csv).  Shorthand for "
       "--set model_options.pricing_mode=<name>.")
      //
      ("price-convention",
       po::value<std::string>(),
       "Market price convention preset: `default`, `cl` (Chile, CEN), "
       "`pe` (Peru, COES), `bo` (Bolivia, CNDC), `pjm`, `nyiso`, `ercot`.  "
       "Selects the existing pricing settings of that market (pjm / nyiso: "
       "fast-start pricing; the others: fixed / restricted pricing); an "
       "explicit --pricing-mode or model_options.pricing_mode wins.  "
       "Sources: docs/market-price-conventions.md.  Shorthand for "
       "--set model_options.price_convention=<name>.")
      //
      ("mip-gap",
       po::value<double>(),
       "Target relative MIP optimality gap (e.g. 0.01 = 1 %); ignored on "
       "continuous LPs.  Shorthand for "
       "--set solver_options.mip_gap=<value>.  Backend mapping: "
       "CPLEX CPX_PARAM_EPGAP, HiGHS mip_rel_gap, Gurobi MIPGap.  Pair "
       "with --time-limit to bound MIP wall-clock when the gap target "
       "is loose.")
      //
      ("time-limit",
       po::value<double>(),
       "Per-solve time limit in seconds (0 = no limit).  Shorthand for "
       "--set solver_options.time_limit=<value>.  Applied to every LP / "
       "MIP solve the backend issues (forward + backward passes in "
       "SDDP, every aperture clone in cascade); the solver aborts the "
       "current solve when wall-clock exceeds the limit.  The limit is "
       "a budget per LP / MIP: algorithm-fallback retries and the "
       "MIP-start stages share it (retries get the remaining time).  "
       "Backend "
       "mapping: CPLEX TILIM, HiGHS time_limit, Gurobi TimeLimit, "
       "MindOpt MAX_TIME, CLP setMaximumSeconds.  Callers should check "
       "`is_optimal()` after solve to detect timeouts.")
      //
      ("mip-start",
       po::value<bool>().implicit_value(/*v=*/true),
       "enable the initial-MIP-solution (warm-start) pipeline: relax -> dive "
       "(propagation dive -> fixed-integer LP verify -> elastic / sub-MIP "
       "repair) -> inject.  Solves the LP relaxation, dives the integer "
       "columns with bound propagation, verifies the start with the "
       "fixed-integer LP (logging its true cost), and injects the FEASIBLE "
       "start so the solver bypasses its costly node-0 heuristic incumbent.  "
       "Shorthand for "
       "--set monolithic_options.mip_start.enabled=true.  Stage controls via "
       "--set monolithic_options.mip_start.<stage>.<field>=<value>: "
       "relax.solver_options.*, relax.check, "
       "relax.on_infeasible=stop|warn|feasopt, relax.report_saturated, "
       "round.threshold, dive.enabled, dive.propagate, dive.verify, "
       "dive.repair_rounds, dive.sub_mip, dive.sub_mip_time_limit, "
       "dive.penalty, dive.elastic_algorithm=barrier|primal|dual|default, "
       "dive.verify_crossover (fixed-integer verify LP: false = barrier "
       "without crossover, the default; true = barrier + primal crossover), "
       "dive.verify_accept_tol (verify LP neither optimal nor proven "
       "infeasible but its point primal infeasibility <= this: a feasible "
       "start; relative, default 1e-8, <= 0 off), "
       "dive.verify_unclear_retry (verify LP neither optimal nor proven "
       "infeasible: false = repair, the default; true = one re-solve with "
       "crossover), "
       "dive.repair_by_unit (elastic repair moves rounded per commitment "
       "unit, startup/shutdown derived from the status: true, the default; "
       "false = per cell), "
       "dive.repair_move_tol (smallest elastic-LP move of an integer cell "
       "that is rounded; default 1e-4, 1e-6 = the old threshold), "
       "dive.elastic_crossover (elastic repair LP under "
       "elastic_algorithm=barrier: false = no crossover, the default; true = "
       "barrier + primal crossover), "
       "dive.polish_vertex (true = re-solve a verified start once by a warm "
       "dual simplex from the relaxation basis and inject the vertex with "
       "check_feasibility; default false), "
       "dive.polish_algorithm=dual|primal|barrier|default (LP of that "
       "polish: dual / primal = warm simplex from the relaxation basis, "
       "dual the default; barrier = cold parallel barrier + forced "
       "crossover), "
       "dive.elastic_time_limit, "
       "domain_rules.min_up_down, "
       "domain_rules.commitment_logic, domain_rules.peak_injection.enabled, "
       "domain_rules.peak_injection.peak_window.{start,end}, "
       "domain_rules.peak_injection.solar_window.{start,end}, "
       "scip_repair.enabled, unserved_guard.enabled, "
       "unserved_guard.drop_on_fail, unserved_guard.tolerance, "
       "unserved_guard.repair_rounds, unserved_guard.rerun_unguarded, "
       "unserved_check.enabled, "
       "unserved_check.tighten, unserved_check.max_rounds, "
       "unserved_check.gap_fraction, unserved_check.min_gap, "
       "unserved_check.min_unserved, unserved_check.tolerance (post-MIP "
       "check, runs without a start too), inject.effort, inject.root_basis, "
       "skip_proven.enabled, skip_proven.gap_factor (skip the MIP when the "
       "relaxation bound proves the verified start within the gap), "
       "reuse_verify_basis (warm fixed-integer LP from the verify basis), "
       "reuse_verify_solution (publish the verify LP's solution instead), "
       "from_file=<path> to "
       "replay a "
       "dumped start, dump_file=<path> to persist this solve's integers for a "
       "later cross-solver replay.")
      //
      ("root-basis-cache",
       po::value<std::string>(),
       "cache/reuse the ROOT LP basis across runs (CPLEX only).  On the FIRST "
       "run the file is absent → the MIP is solved cold and the root LP basis "
       "is written to <path>; on LATER runs the basis is loaded and installed "
       "before the MIP solve, so CPLEX enters the root at the optimal vertex "
       "via primal simplex (≈0 simplex iterations), skipping the cold "
       "barrier+crossover.  The root LP relaxation is identical across "
       "warm-start runs (the integer MIP-start only feeds the incumbent "
       "heuristic), so the cached basis is exact.  Shorthand for --set "
       "monolithic_options.mip_start.root_basis_cache_file=<path>.")
      //
      // ---- deprecated options (still parsed; hidden from `--help`) ----
      //
      // Each flag below emits a deprecation warning via `warn_deprecated_cli`
      // and points the user at the canonical `--set <path>=<value>` form.
      // Migration map (old flag → new --set path):
      //   --sddp-cpu-factor       -> --set sddp_options.pool_cpu_factor=...
      //   --input-directory  / -D -> --set input_directory=...
      //   --input-format     / -F -> --set input_format=...
      //   --output-directory / -d -> --set output_directory=...
      //   --output-format    / -f -> --set output_format=...
      //   --output-compression/-C -> --set output_compression=...
      //   --use-single-bus   / -b -> --set model_options.use_single_bus=...
      //   --use-kirchhoff    / -k -> --set model_options.use_kirchhoff=...
      //   --lp-debug              -> --set lp_debug=...
      //   --lp-compression        -> --set lp_compression=...
      //   --lp-coeff-ratio        -> --set
      //   lp_matrix_options.lp_coeff_ratio_threshold=...
      //   --algorithm        / -a -> --set solver_options.algorithm=...
      //   --threads          / -t -> --set solver_options.threads=...
      //   --cut-directory         -> --set sddp_options.cut_directory=...
      //   --log-directory         -> --set log_directory=...
      //   --sddp-max-iterations   -> --set sddp_options.max_iterations=...
      //   --sddp-min-iterations   -> --set sddp_options.min_iterations=...
      //   --sddp-convergence-tol  -> --set sddp_options.convergence_tol=...
      //   --sddp-elastic-penalty  -> --set sddp_options.elastic_penalty=...
      //   --sddp-elastic-mode     -> --set sddp_options.elastic_mode=...
      ("sddp-cpu-factor",
       po::value<double>(),
       "deprecated alias for --cpu-factor (SDDP work-pool over-commit "
       "factor); kept for backward compatibility")  //
      ("merge-rule",
       po::value<std::string>(),
       "how several planning files are merged: 'legacy' (default; arrays "
       "appended, any repeated uid is an error) or 'by-uid' (the "
       "gtopt::merge_by_uid rule: an identical repeat of an element is "
       "accepted, a different one is an error naming both files)")  //
      ("dump-case",
       "merge the given case files with the merge_by_uid rule, print the "
       "result as one RFC 8785 JSON object (ok, merged, issues, elements) "
       "and exit: 0 when they merge, 2 on a conflict")  //
      ("input-directory,D",
       po::value<std::string>(),
       "directory holding input time-series files (default: 'input'); "
       "deprecated shorthand for --set input_directory=<dir>")  //
      ("input-format,F",
       po::value<std::string>(),
       "preferred input file format: parquet | csv (default: parquet); "
       "deprecated shorthand for --set input_format=<fmt>")  //
      ("output-directory,d",
       po::value<std::string>(),
       "directory for solution output files (default: 'output' next to the "
       "planning JSON, 'results' inside a case directory); "
       "deprecated shorthand for --set output_directory=<dir>")  //
      ("output-format,f",
       po::value<std::string>(),
       "output file format: parquet | csv (default: parquet); "
       "deprecated shorthand for --set output_format=<fmt>")  //
      ("output-compression,C",
       po::value<std::string>(),
       "Parquet output compression codec: lz4 | snappy | zstd | gzip | none "
       "(default: zstd); deprecated shorthand for --set "
       "output_compression=<codec>")  //
      ("use-single-bus,b",
       po::value<bool>().implicit_value(/*v=*/true),
       "copper-plate (single-bus) mode: ignore network topology and line "
       "limits; deprecated shorthand for --set "
       "model_options.use_single_bus=<bool> "
       "(default when flag is given without value: true)")  //
      ("use-kirchhoff,k",
       po::value<bool>().implicit_value(/*v=*/true),
       "apply DC-OPF Kirchhoff voltage-angle constraints (default: true); "
       "deprecated shorthand for --set model_options.use_kirchhoff=<bool>")  //
      ("lp-debug",
       po::value<bool>().implicit_value(/*v=*/true),
       "save LP debug files to log_directory: a single monolithic.lp for "
       "the monolithic solver, or one per-(scene, phase) LP file for every "
       "SDDP pass selected by sddp_options.lp_debug_passes; deprecated "
       "shorthand for "
       "--set lp_debug=<bool> (default when flag is given without "
       "value: true)")  //
      ("lp-error",
       po::value<bool>().implicit_value(/*v=*/true),
       "write an error LP file to log_directory when a cell is infeasible, and "
       "keep the col/row name metadata needed to write it (independent of "
       "lp-debug); deprecated shorthand for --set lp_error=<bool> (default "
       "when flag is "
       "given without value: true)")  //
      ("lp-compression",
       po::value<std::string>(),
       "compression codec for LP debug files (default: zstd) and, when "
       "given, for the --lp-file dump: gzip | zstd | none; deprecated "
       "shorthand for "
       "--set lp_compression=<codec>")  //
      ("lp-coeff-ratio",
       po::value<double>(),
       "warn when the LP max/min |coefficient| ratio exceeds this threshold "
       "(default: 1e7); deprecated shorthand for --set "
       "lp_matrix_options.lp_coeff_ratio_threshold=<ratio>")  //
      ("algorithm,a",
       po::value<std::string>(),
       "LP algorithm: default | primal | dual | barrier | automatic "
       "(or 0..4); "
       "deprecated shorthand for --set solver_options.algorithm=<algo>")  //
      ("threads,t",
       po::value<int>(),
       "solver thread count (default: solver-specific); deprecated shorthand "
       "for "
       "--set solver_options.threads=<n>")  //
      ("cut-directory",
       po::value<std::string>(),
       "directory under output_directory for SDDP Benders cut files "
       "(default: 'cuts'); deprecated shorthand for --set "
       "sddp_options.cut_directory=<dir>")  //
      ("log-directory",
       po::value<std::string>(),
       "directory for solver log + LP-debug files (default: 'logs'); "
       "deprecated shorthand for --set log_directory=<dir>")  //
      ("sddp-max-iterations",
       po::value<int>(),
       "maximum SDDP forward/backward iterations (default: 100); "
       "deprecated shorthand for --set sddp_options.max_iterations=<n>")  //
      ("sddp-min-iterations",
       po::value<int>(),
       "minimum SDDP iterations before convergence is considered "
       "(default: 1); deprecated shorthand for --set "
       "sddp_options.min_iterations=<n>")  //
      ("sddp-convergence-tol",
       po::value<double>(),
       "relative gap tolerance for SDDP convergence (default: 0.01); "
       "deprecated shorthand for --set sddp_options.convergence_tol=<eps>")  //
      ("sddp-elastic-penalty",
       po::value<double>(),
       "penalty coefficient for elastic slack variables in the SDDP "
       "feasibility filter; deprecated shorthand for --set "
       "sddp_options.elastic_penalty=<val>")  //
      ("sddp-elastic-mode",
       po::value<std::string>(),
       "elastic-filter mode: chinneck | iis | single_cut | cut | multi_cut "
       "| state_repair (alias plp) | elastic_recursive (default: "
       "elastic_recursive). "
       "chinneck/iis: IIS-filtered per-bound cuts; single_cut/cut: one "
       "aggregated Benders fcut from the elastic clone's fixing-row duals; "
       "multi_cut: one signed bound cut per activated slack; state_repair "
       "(alias plp): PLP-exact per-reservoir minimal-repair cuts "
       "(AgrElastici parity); elastic_recursive: Fullner-Rebennack "
       "SIAM-Rev-2023 recursive aggregated cut that also relaxes installed "
       "fcut rows (+z) and folds their intercepts.  state_repair/"
       "elastic_recursive tune via --set sddp_options.fact_eps=<eps> and "
       "--set sddp_options.fact_max_cycles=<n>; deprecated shorthand for --set "
       "sddp_options.elastic_mode=<mode>")  //
      ("constraint-mode",
       po::value<std::string>(),
       "UserConstraint resolver strictness: "
       "strict (default; abort on any unresolved element ref), "
       "normal (drop a constraint when ALL terms are unresolved; emit a "
       "warning), "
       "debug (drop unresolved terms silently and continue — for "
       "iterative parser work where dangling LHS refs are expected; pair "
       "with `plexos2gtopt --lax-uc-refs` for the matching converter-side "
       "leniency).  Shorthand for --set "
       "planning_options.constraint_mode=<mode>");
  for (const auto flag : deprecated_cli_flags) {
    desc.hide(std::string {flag});
  }
  return desc;
}

/**
 * @brief Apply command-line options to a Planning object
 *
 * Updates the planning options based on parsed command-line values.
 *
 * @param planning The Planning object to update
 * @param use_single_bus Optional single-bus mode flag
 * @param use_kirchhoff Optional Kirchhoff mode flag
 * @param input_directory Optional input directory path
 * @param input_format Optional input format string
 * @param output_directory Optional output directory path
 * @param output_format Optional output format string
 * @param output_compression Optional compression codec string
 * @param cut_directory Optional directory for SDDP cut files
 * @param log_directory Optional directory for log/debug LP files
 * @param sddp_max_iterations Optional SDDP max iterations
 * @param sddp_convergence_tol Optional SDDP convergence tolerance
 * @param sddp_elastic_penalty Optional elastic penalty coefficient
 * @param sddp_elastic_mode Optional elastic filter mode string
 * @param sddp_num_apertures Optional number of SDDP apertures
 * @param lp_debug Optional flag to enable LP debug output
 * @param lp_error Optional flag to write an error LP file for infeasible
 *        cells (independent of lp_debug)
 * @param lp_compression Optional LP output compression codec string
 * @param lp_coeff_ratio_threshold Optional threshold for LP coefficient ratio
 */
inline void apply_cli_options(
    Planning& planning,  // NOLINT(misc-const-correctness)
    const std::optional<bool>& use_single_bus,
    const std::optional<bool>& use_kirchhoff,
    const std::optional<std::string>& input_directory,
    const std::optional<std::string>& input_format,
    const std::optional<std::string>& output_directory,
    const std::optional<std::string>& output_format,
    const std::optional<std::string>& output_compression,
    const std::optional<std::string>& cut_directory = {},
    const std::optional<std::string>& log_directory = {},
    const std::optional<int>& sddp_max_iterations = {},
    const std::optional<double>& sddp_convergence_tol = {},
    const std::optional<double>& sddp_elastic_penalty = {},
    const std::optional<std::string>& sddp_elastic_mode = {},
    const std::optional<int>& sddp_num_apertures = {},
    const std::optional<bool>& lp_debug = {},
    const std::optional<bool>& lp_error = {},
    const std::optional<std::string>& lp_compression = {},
    const std::optional<double>& lp_coeff_ratio_threshold = {})
{
  // Post-§11 (2026-05-17): write into `model_options` since the
  // legacy top-level mirrors on `PlanningOptions` were removed.
  if (use_single_bus) {
    planning.options.model_options.use_single_bus = use_single_bus;
  }

  if (use_kirchhoff) {
    planning.options.model_options.use_kirchhoff = use_kirchhoff;
  }

  if (output_directory) {
    planning.options.output_directory = output_directory.value();
  }

  if (input_directory) {
    planning.options.input_directory = input_directory.value();
  }

  if (output_format) {
    planning.options.output_format =
        require_enum<DataFormat>("output-format", output_format.value());
  }

  if (output_compression) {
    planning.options.output_compression = require_enum<CompressionCodec>(
        "output-compression", output_compression.value());
  }

  if (input_format) {
    planning.options.input_format =
        require_enum<DataFormat>("input-format", input_format.value());
  }

  if (cut_directory) {
    planning.options.sddp_options.cut_directory = cut_directory.value();
  }

  if (log_directory) {
    planning.options.log_directory = log_directory.value();
  }

  if (sddp_max_iterations) {
    planning.options.sddp_options.max_iterations = sddp_max_iterations;
  }

  if (sddp_convergence_tol) {
    planning.options.sddp_options.convergence_tol = sddp_convergence_tol;
  }

  if (sddp_elastic_penalty) {
    planning.options.sddp_options.elastic_penalty = sddp_elastic_penalty;
  }

  if (sddp_elastic_mode) {
    planning.options.sddp_options.elastic_mode =
        require_enum<ElasticFilterMode>("sddp-elastic-mode",
                                        sddp_elastic_mode.value());
  }

  if (sddp_num_apertures) {
    // Direct mapping to SddpOptions::num_apertures — the C++ side
    // truncates each phase's Phase.apertures to the first N entries.
    // Combined with the wettest-first sort applied by plp2gtopt this
    // selects the N wettest apertures per phase.  Per-level overrides
    // are available via --set
    // cascade_options.level_array.N.sddp_options.num_apertures=K.
    planning.options.sddp_options.num_apertures = *sddp_num_apertures;
  }

  // `--lp-debug` and `--lp-error` are independent flags.  `--lp-error` used
  // to be applied only inside the `--lp-debug` branch, so `--lp-error` alone
  // never reached the planning, and `--lp-debug` alone clobbered a JSON
  // `lp_error: true` with nullopt.
  if (lp_debug) {
    planning.options.lp_debug = lp_debug;
  }
  if (lp_error) {
    planning.options.lp_error = lp_error;
  }

  if (lp_compression) {
    planning.options.lp_compression = require_enum<CompressionCodec>(
        "lp-compression", lp_compression.value());
  }

  if (lp_coeff_ratio_threshold) {
    planning.options.lp_matrix_options.lp_coeff_ratio_threshold =
        lp_coeff_ratio_threshold;
  }
}

/// @brief Emit a deprecation warning for a CLI option replaceable by --set.
/// @param opt       The optional value to check (warning only if it has a
/// value)
/// @param cli_flag  The deprecated CLI flag name
/// @param set_path  The --set key path that replaces it
template<typename T>
void warn_deprecated_cli(const std::optional<T>& opt,
                         std::string_view cli_flag,
                         std::string_view set_path)
{
  if (opt.has_value()) {
    SPDLOG_WARN(
        "--{} is deprecated, use: --set {}={}", cli_flag, set_path, *opt);
  }
}

/// @brief Specialisation for bool (prints true/false instead of 1/0).
inline void warn_deprecated_cli(const std::optional<bool>& opt,
                                std::string_view cli_flag,
                                std::string_view set_path)
{
  if (opt.has_value()) {
    SPDLOG_WARN("--{} is deprecated, use: --set {}={}",
                cli_flag,
                set_path,
                *opt ? "true" : "false");
  }
}

/// @brief Overload for string options — no conversion needed.
inline void warn_deprecated_cli(const std::optional<std::string>& opt,
                                std::string_view cli_flag,
                                std::string_view set_path)
{
  if (opt.has_value()) {
    SPDLOG_WARN(
        "--{} is deprecated, use: --set {}={}", cli_flag, set_path, *opt);
  }
}

/// @brief Emit the "--flag is deprecated, use --set" warnings for every
/// deprecated CLI flag set in @p opts.
inline void warn_deprecated_cli_flags(const MainOptions& opts)
{
  warn_deprecated_cli(opts.use_single_bus, "use-single-bus", "use_single_bus");
  warn_deprecated_cli(opts.use_kirchhoff, "use-kirchhoff", "use_kirchhoff");
  if (!opts.dirs_auto_resolved) {
    warn_deprecated_cli(
        opts.input_directory, "input-directory", "input_directory");
    warn_deprecated_cli(
        opts.output_directory, "output-directory", "output_directory");
    warn_deprecated_cli(
        opts.cut_directory, "cut-directory", "sddp_options.cut_directory");
    warn_deprecated_cli(opts.log_directory, "log-directory", "log_directory");
  }
  warn_deprecated_cli(opts.input_format, "input-format", "input_format");
  warn_deprecated_cli(opts.output_format, "output-format", "output_format");
  warn_deprecated_cli(
      opts.output_compression, "output-compression", "output_compression");
  warn_deprecated_cli(opts.sddp_max_iterations,
                      "sddp-max-iterations",
                      "sddp_options.max_iterations");
  warn_deprecated_cli(opts.sddp_min_iterations,
                      "sddp-min-iterations",
                      "sddp_options.min_iterations");
  warn_deprecated_cli(opts.sddp_convergence_tol,
                      "sddp-convergence-tol",
                      "sddp_options.convergence_tol");
  warn_deprecated_cli(opts.sddp_elastic_penalty,
                      "sddp-elastic-penalty",
                      "sddp_options.elastic_penalty");
  warn_deprecated_cli(
      opts.sddp_elastic_mode, "sddp-elastic-mode", "sddp_options.elastic_mode");
  if (opts.algorithm.has_value()) {
    SPDLOG_WARN(
        "--algorithm is deprecated, use: --set solver_options"
        ".algorithm={}",
        enum_name(*opts.algorithm));
  }
  warn_deprecated_cli(opts.threads, "threads", "solver_options.threads");
  warn_deprecated_cli(opts.lp_debug, "lp-debug", "lp_debug");
  warn_deprecated_cli(opts.lp_error, "lp-error", "lp_error");
  warn_deprecated_cli(opts.lp_compression, "lp-compression", "lp_compression");
  warn_deprecated_cli(opts.lp_coeff_ratio_threshold,
                      "lp-coeff-ratio",
                      "lp_matrix_options.lp_coeff_ratio_threshold");
}

/**
 * @brief Apply command-line options from a MainOptions struct to a Planning
 * object
 *
 * Convenience overload that takes a @c MainOptions struct directly, delegating
 * to the individual-parameter overload.
 *
 * @param planning The Planning object to update
 * @param opts     The MainOptions containing the option overrides
 */
inline void apply_cli_options(Planning& planning, const MainOptions& opts)
{
  // Emit deprecation warnings for options replaceable by --set.
  // Skip directory warnings when auto-resolved from a directory argument
  // (these are internal, not user-provided CLI flags), and skip them all
  // for config-file defaults (they are not CLI flags either).
  if (!opts.from_config_file) {
    warn_deprecated_cli_flags(opts);
  }
  // `--constraint-mode` is a permanent CLI shorthand for
  // `--set planning_options.constraint_mode=...` — no deprecation
  // warning, but the apply step below routes the override.
  if (opts.constraint_mode) {
    planning.options.constraint_mode = require_enum<ConstraintMode>(
        "constraint-mode", opts.constraint_mode.value());
  }

  apply_cli_options(planning,
                    opts.use_single_bus,
                    opts.use_kirchhoff,
                    opts.input_directory,
                    opts.input_format,
                    opts.output_directory,
                    opts.output_format,
                    opts.output_compression,
                    opts.cut_directory,
                    opts.log_directory,
                    opts.sddp_max_iterations,
                    opts.sddp_convergence_tol,
                    opts.sddp_elastic_penalty,
                    opts.sddp_elastic_mode,
                    opts.sddp_num_apertures,
                    opts.lp_debug,
                    opts.lp_error,
                    opts.lp_compression,
                    opts.lp_coeff_ratio_threshold);

  // Additional SDDP options not in the positional overload
  if (opts.sddp_min_iterations) {
    planning.options.sddp_options.min_iterations = opts.sddp_min_iterations;
  }
  if (opts.sddp_aperture_chunk_mode) {
    planning.options.sddp_options.aperture_chunk_mode =
        require_enum<ApertureChunkMode>("aperture-chunk-mode",
                                        *opts.sddp_aperture_chunk_mode);
  }
  if (opts.sddp_aperture_chunk_size) {
    planning.options.sddp_options.aperture_chunk_size =
        opts.sddp_aperture_chunk_size;
  }
  if (opts.sddp_aperture_failure_dump) {
    planning.options.sddp_options.aperture_failure_dump =
        require_enum<ApertureFailureDump>("aperture-failure-dump",
                                          *opts.sddp_aperture_failure_dump);
  }
  if (opts.sddp_aperture_failure_dump_max) {
    planning.options.sddp_options.aperture_failure_dump_max =
        opts.sddp_aperture_failure_dump_max;
  }
  if (opts.sddp_aperture_rescue) {
    planning.options.sddp_options.aperture_rescue =
        require_enum<ApertureRescueMode>("aperture-rescue",
                                         *opts.sddp_aperture_rescue);
  }
  if (opts.sddp_aperture_timeout_retry) {
    planning.options.sddp_options.aperture_timeout_retry =
        require_enum<ApertureTimeoutRetry>("aperture-timeout-retry",
                                           *opts.sddp_aperture_timeout_retry);
  }
  if (opts.sddp_infeasibility_dump_after) {
    planning.options.sddp_options.infeasibility_dump_after =
        opts.sddp_infeasibility_dump_after;
  }
  // Translation shim: `--lp-dump-backward <dir>` (and the legacy
  // `GTOPT_DUMP_BACKWARD_LP=<dir>` env var) map onto the unified
  // `lp_debug` + `lp_debug_passes` mechanism.  Sets `lp_debug=true`,
  // routes the dump under `<dir>` (overrides `log_directory`), and
  // ensures the `backward` token is selected (or `all` is preserved
  // if the user already configured a richer pass list).
  std::optional<std::string> dump_dir = opts.lp_dump_backward;
  if (!dump_dir) {
    if (const auto* env = std::getenv("GTOPT_DUMP_BACKWARD_LP");
        env != nullptr && *env != '\0')
    {
      dump_dir = std::string(env);
    }
  }
  if (dump_dir) {
    planning.options.lp_debug = true;
    planning.options.log_directory = *dump_dir;
    auto& passes = planning.options.sddp_options.lp_debug_passes;
    auto already_includes_backward = [&](std::string_view s) noexcept
    {
      // Tokens are case-insensitive, comma-separated.  Match
      // `backward` or `all`.
      std::string_view rest = s;
      while (!rest.empty()) {
        const auto comma = rest.find(',');
        const auto raw =
            (comma == std::string_view::npos) ? rest : rest.substr(0, comma);
        // Trim surrounding whitespace.
        std::size_t lo = 0;
        std::size_t hi = raw.size();
        while (lo < hi && (raw[lo] == ' ' || raw[lo] == '\t')) {
          ++lo;
        }
        while (hi > lo && (raw[hi - 1] == ' ' || raw[hi - 1] == '\t')) {
          --hi;
        }
        const auto tok = raw.substr(lo, hi - lo);
        const auto eq_ci = [](std::string_view a, std::string_view b)
        {
          if (a.size() != b.size()) {
            return false;
          }
          for (std::size_t i = 0; i < a.size(); ++i) {
            const auto av = static_cast<unsigned char>(a[i]);
            const auto bv = static_cast<unsigned char>(b[i]);
            const auto al = (av >= 'A' && av <= 'Z')
                ? static_cast<unsigned char>(av + 32U)
                : av;
            const auto bl = (bv >= 'A' && bv <= 'Z')
                ? static_cast<unsigned char>(bv + 32U)
                : bv;
            if (al != bl) {
              return false;
            }
          }
          return true;
        };
        if (eq_ci(tok, "backward") || eq_ci(tok, "all")) {
          return true;
        }
        if (comma == std::string_view::npos) {
          break;
        }
        rest.remove_prefix(comma + 1);
      }
      return false;
    };
    if (!passes.has_value() || passes->empty()) {
      passes = std::string("backward");
    } else if (!already_includes_backward(*passes)) {
      passes = *passes + ",backward";
    }
  }
  if (opts.sddp_hot_start) {
    // `--hot-start` keeps a mode already chosen in the JSON / `--set`
    // (keep / append / replace) and defaults to `replace` otherwise;
    // `--hot-start=false` turns hot start off.
    auto& mode = planning.options.sddp_options.cut_recovery_mode;
    if (!*opts.sddp_hot_start) {
      mode = HotStartMode::none;
    } else if (mode.value_or(HotStartMode::none) == HotStartMode::none) {
      mode = HotStartMode::replace;
    }
  }

  // `--fcut-log` is a permanent CLI shorthand for
  // `--set sddp_options.fcut_log=...` — no deprecation warning.
  if (opts.fcut_log) {
    planning.options.sddp_options.fcut_log = opts.fcut_log;
  }

  // `--manifest` / `--deterministic`: CLI shorthands for the
  // `integrity_options` members.
  if (opts.run_manifest) {
    planning.options.integrity_options.manifest = opts.run_manifest;
  }
  if (opts.deterministic) {
    planning.options.integrity_options.deterministic = opts.deterministic;
  }
  if (opts.policy_file) {
    planning.options.integrity_options.policy_file = opts.policy_file;
  }
  if (opts.input_verify) {
    planning.options.integrity_options.input_verify = opts.input_verify;
  }
  if (opts.output_cert) {
    planning.options.integrity_options.output_cert = opts.output_cert;
  }
  if (opts.decrypt_key_file) {
    planning.options.integrity_options.decrypt_key_file = opts.decrypt_key_file;
  }
  if (opts.encrypt_outputs) {
    planning.options.integrity_options.encrypt_outputs = opts.encrypt_outputs;
  }
  if (opts.bidder_keys_dir) {
    planning.options.integrity_options.bidder_keys_dir = opts.bidder_keys_dir;
  }

  // --recover gates whether recovery happens at all.
  // When not passed (or explicitly false), force recovery_mode to "none"
  // so JSON config alone cannot trigger recovery.  `--hot-start` is the
  // explicit CLI request to load cuts: without `--recover` it enables
  // cut-only recovery (`recovery_mode = cuts`, no state variables).
  // `--hot-start --recover=false` keeps the old no-load behaviour.  A hot
  // start that ends up with recovery off is never silent: it warns.
  //
  // Not for the config-file layer (`from_config_file`): it is applied
  // BELOW the CLI (`apply_config_file_defaults`, always present, empty
  // when no config file is loaded) and never carries `recover`, so the
  // gate would force `recovery_mode = none` into the planning before the
  // real CLI flags run, and a later `--recover` then kept that `none`
  // (`--recover` alone restarted every cascade level cold).
  if (!opts.from_config_file && !opts.recover.value_or(false)) {
    auto& sddp = planning.options.sddp_options;
    const bool hot = sddp.cut_recovery_mode.value_or(
                         DefaultRef<HotStartMode> {"sddp", "cut-recovery-mode"})
        != HotStartMode::none;
    if (hot && opts.sddp_hot_start.value_or(false) && !opts.recover) {
      sddp.recovery_mode = RecoveryMode::cuts;
      SPDLOG_INFO(
          "--hot-start: loading cuts (cut_recovery_mode = {}, "
          "recovery_mode = cuts)",
          enum_name(sddp.cut_recovery_mode.value_or(
              DefaultRef<HotStartMode> {"sddp", "cut-recovery-mode"})));
    } else {
      sddp.recovery_mode = RecoveryMode::none;
      if (hot || sddp.cuts_input_file.has_value()) {
        SPDLOG_WARN(
            "SDDP hot start requested (cut_recovery_mode = {}{}) but "
            "recovery is off, so NO cut is loaded: pass --hot-start "
            "(cut-only recovery) or --recover",
            enum_name(sddp.cut_recovery_mode.value_or(
                DefaultRef<HotStartMode> {"sddp", "cut-recovery-mode"})),
            sddp.cuts_input_file
                ? std::format(", cuts_input_file = '{}'", *sddp.cuts_input_file)
                : std::string {});
      }
    }
  }

  if (opts.no_mip.value_or(false)) {
    // `--no-mip` LP-relaxes every phase by forcing
    // `model_options.continuous_phases = "all"`.  Overrides any JSON
    // value so the shortcut is uniformly authoritative — users who want
    // a partial relaxation should drop the flag and set
    // `continuous_phases` directly via `--set`.
    planning.options.model_options.continuous_phases = OptName {"all"};
  }

  if (opts.naming_dialect.has_value()) {
    planning.options.model_options.naming_dialect = opts.naming_dialect;
  }

  if (opts.lp_label_style.has_value()) {
    // CLI > JSON > default `compact` (see the LP extended-labels design note
    // §7.4).  Validated eagerly; the canonical name is stored.
    planning.options.model_options.lp_label_style =
        OptName {std::string {enum_name(require_enum<LpLabelStyle>(
            "lp-label-style", *opts.lp_label_style))}};
  }

  if (opts.pricing_mode.has_value()) {
    // Validate eagerly (a typo must not silently run `fixed`) and store
    // the canonical name.
    planning.options.model_options.pricing_mode =
        OptName {std::string {enum_name(
            require_enum<PricingMode>("pricing-mode", *opts.pricing_mode))}};
  }

  if (opts.price_convention.has_value()) {
    planning.options.model_options.price_convention =
        OptName {std::string {enum_name(require_enum<PriceConvention>(
            "price-convention", *opts.price_convention))}};
  }

  if (opts.mip_gap.has_value()) {
    // CLI shortcut wins over any prior JSON setting — `--set
    // solver_options.mip_gap=…` is still available for full control,
    // but the bespoke flag is uniformly authoritative when both fire.
    planning.options.solver_options.mip_gap = opts.mip_gap;
  }

  if (opts.time_limit.has_value()) {
    // CLI wins over JSON, same pattern as --mip-gap.  0 means "no
    // limit" — the SolverOptions::time_limit field is optional so we
    // pass the raw value through; backends apply only when *value > 0.
    planning.options.solver_options.time_limit = opts.time_limit;
  }

  if (opts.mip_start_enable.has_value()) {
    // CLI flag → monolithic_options.mip_start.enabled.  The staged controls
    // stay reachable via `--set
    // monolithic_options.mip_start.<stage>.<field>=…`.
    auto& mip_start = planning.options.monolithic_options.mip_start;
    if (!mip_start.has_value()) {
      mip_start.emplace();
    }
    mip_start->enabled = *opts.mip_start_enable;
  }

  if (opts.root_basis_cache_file.has_value()
      && !opts.root_basis_cache_file->empty())
  {
    // CLI flag → monolithic_options.mip_start.root_basis_cache_file.  Does NOT
    // toggle `mip_start.enabled`: caching the root LP basis is independent of
    // the integer-seed pipeline (the relaxation is identical either way).
    auto& mip_start = planning.options.monolithic_options.mip_start;
    if (!mip_start.has_value()) {
      mip_start.emplace();
    }
    mip_start->root_basis_cache_file = *opts.root_basis_cache_file;
  }

  if (opts.no_scale.value_or(false)) {
    // `--no-scale` disables every auto-scaling / equilibration
    // mechanism for debug / physical-unit validation, and
    // intentionally OVERRIDES JSON values to ensure full coverage.
    // This is used as a diagnostic for cut-construction unit math
    // (e.g. the large hydrothermal case's LB-compounding bug, where
    // scale_objective=1000 in the JSON would otherwise leak through
    // and prevent isolation of scale-related defects).
    //
    // To probe a specific scale axis in isolation, leave `--no-scale`
    // off and set just that one value via `--set <path>=<value>`.
    planning.options.model_options.scale_objective = 1.0;
    planning.options.model_options.scale_theta = 1.0;
    planning.options.model_options.scale_loss_link = 1.0;
    planning.options.lp_matrix_options.equilibration_method =
        LpEquilibrationMethod::none;
    // Kill switch for the per-element auto-scale heuristics in
    // `PlanningLP::auto_scale_theta / _reservoirs / _lng_terminals /
    // _storage`
    // — without this the reservoir energy/flow variable_scales would
    // still be computed and applied at LP construction.
    planning.options.model_options.auto_scale = false;
  }

  if (opts.lp_reduction.value_or(DefaultRef<Bool> {"model", "lp-reduction"})) {
    // `--lp-reduction` turns ON the SOURCE zero-column/row elimination
    // (default is OFF).  Intended for weak-presolve backends (CLP / CBC /
    // HiGHS) that benefit from the smaller LP; CPLEX/Gurobi presolve
    // reduces the un-reduced LP equivalently so they gain nothing.
    planning.options.model_options.lp_reduction = true;
  }
  if (opts.no_lp_reduction.value_or(false)) {
    // `--no-lp-reduction` force-disables it (the default), overriding a
    // JSON `model_options.lp_reduction=true`.  Applied last so it wins if
    // both flags are passed.
    planning.options.model_options.lp_reduction = false;
  }
  if (opts.no_line_losses.value_or(false)) {
    // `--no-line-losses`: global losses off AND forced on every line
    // (per-line `use_line_losses = true` would otherwise keep them).
    planning.options.model_options.use_line_losses = false;
    planning.options.model_options.line_losses_override = true;
  }
  if (opts.allow_oversupply.value_or(
          DefaultRef<Bool> {"model", "allow-oversupply"}))
  {
    // `--allow-oversupply` relaxes the bus balance to `generation ≥
    // demand` (free disposal of surplus).
    planning.options.model_options.allow_oversupply = true;
  }

  if (opts.memory_saving) {
    // Map the string to the LowMemoryMode enum and apply to the SDDP
    // side of the equation.
    planning.options.sddp_options.low_memory_mode =
        require_enum<LowMemoryMode>("memory-saving", *opts.memory_saving);
    // solver_options.memory_emphasis (CPLEX CPX_PARAM_MEMORYEMPHASIS) is
    // NOT implied: it trades solve speed for memory and stays a separate
    // opt-in (`--set solver_options.memory_emphasis=true`).
  }
  if (opts.memory_checksum) {
    planning.options.sddp_options.memory_checksum = *opts.memory_checksum;
  }

  // CPU quota: clamp `physical_concurrency()` once for the rest of the
  // process so every work-pool factory's `cpu_factor × physical_cores`
  // calculation gets the right slice of the host.  Must happen before
  // any pool is constructed.  Values outside (0, 100) are silently
  // ignored by `set_cpu_quota_pct` (no-op clamp).
  if (opts.cpu_quota) {
    set_cpu_quota_pct(*opts.cpu_quota);
    if (get_cpu_quota_pct() > 0.0) {
      SPDLOG_INFO("cpu-quota={:.0f}% → effective physical cores: {} of {}",
                  *opts.cpu_quota,
                  physical_concurrency(),
                  detected_physical_concurrency());
    } else {
      SPDLOG_WARN(
          "cpu-quota={} is outside (0, 100) — ignored; "
          "physical_concurrency()={}",
          *opts.cpu_quota,
          physical_concurrency());
    }
  }

  // Memory quota: translate "% of MemTotal" to an absolute MB value
  // and route through the existing `pool_memory_limit_mb` pipeline.
  // Takes precedence over `--memory-limit` when both are set.
  std::optional<double> resolved_memory_limit_mb;
  if (opts.memory_quota && *opts.memory_quota > 0.0
      && *opts.memory_quota < 100.0)
  {
    const auto snap = MemoryMonitor::get_system_memory_snapshot();
    if (snap.total_mb > 0.0) {
      resolved_memory_limit_mb = snap.total_mb * (*opts.memory_quota) / 100.0;
      SPDLOG_INFO("memory-quota={:.0f}% of {:.0f} MB → memory_limit={:.0f} MB",
                  *opts.memory_quota,
                  snap.total_mb,
                  *resolved_memory_limit_mb);
    } else {
      SPDLOG_WARN(
          "memory-quota={}% requested but MemTotal could not be read; "
          "ignoring",
          *opts.memory_quota);
    }
  } else if (opts.memory_quota) {
    SPDLOG_WARN("memory-quota={} is outside (0, 100) — ignored",
                *opts.memory_quota);
  }

  if (resolved_memory_limit_mb) {
    planning.options.sddp_options.pool_memory_limit_mb =
        resolved_memory_limit_mb;
  } else if (opts.memory_limit) {
    planning.options.sddp_options.pool_memory_limit_mb =
        parse_memory_size(*opts.memory_limit, "memory-limit");
  }

  if (opts.swap_limit) {
    planning.options.sddp_options.pool_max_process_swap_mb =
        parse_memory_size(*opts.swap_limit, "swap-limit");
  }
  if (opts.swap_growth) {
    planning.options.sddp_options.pool_swap_growth_mb =
        parse_memory_size(*opts.swap_growth, "swap-growth");
  }

  if (opts.sddp_cpu_factor) {
    planning.options.sddp_options.pool_cpu_factor = opts.sddp_cpu_factor;
  }

  if (opts.build_mode) {
    planning.options.build_mode =
        require_enum<BuildMode>("build-mode", *opts.build_mode);
  }

  if (opts.write_out) {
    planning.options.write_out = parse_output_selection(*opts.write_out);
  }

  if (opts.signal_handling) {
    planning.options.signal_handling =
        require_enum<SignalHandling>("signal-handling", *opts.signal_handling);
  }

  // CLI solver shortcuts → solver_options
  if (opts.algorithm) {
    planning.options.solver_options.algorithm = *opts.algorithm;
  }
  if (opts.threads) {
    planning.options.solver_options.threads = *opts.threads;
  }
}

/**
 * @brief Build LpMatrixOptions from internal parameters
 *
 * @param enable_names         Whether to enable column/row name generation
 * @param matrix_eps           Optional epsilon tolerance for matrix
 *                             coefficients
 * @param compute_stats        Whether to compute LP statistics (default
 *                             false)
 * @param lp_solver            Optional solver name to use
 * @param equilibration_method Optional equilibration method
 * @return LpMatrixOptions configured according to the parameters
 */
[[nodiscard]] inline LpMatrixOptions make_lp_matrix_options(
    bool enable_names,
    const std::optional<double>& matrix_eps,
    bool compute_stats = false,
    const std::optional<std::string>& lp_solver = {},
    std::optional<LpEquilibrationMethod> equilibration_method = {})
{
  LpMatrixOptions lp_matrix_opts;
  lp_matrix_opts.eps = matrix_eps.value_or(0);
  lp_matrix_opts.col_with_names = enable_names;
  lp_matrix_opts.row_with_names = enable_names;
  lp_matrix_opts.col_with_name_map = enable_names;
  lp_matrix_opts.row_with_name_map = enable_names;
  lp_matrix_opts.compute_stats = compute_stats;
  lp_matrix_opts.solver_name = lp_solver.value_or("");
  lp_matrix_opts.equilibration_method = equilibration_method;

  return lp_matrix_opts;
}

/**
 * @brief Build a MainOptions struct from a parsed CLI variables_map.
 *
 * Extracts every gtopt_main option from @p vm into a @c MainOptions value.
 * @p system_files is taken from the positional arguments already pulled out
 * by the caller (they are not stored in @p vm by default).
 *
 * @param vm           Parsed CLI variables map (from po::store/po::notify)
 * @param system_files Positional system-file arguments
 * @return Fully populated MainOptions
 */
[[nodiscard]] inline MainOptions parse_main_options(
    const po::variables_map& vm, std::vector<std::string> system_files)
{
  return MainOptions {
      .planning_files = std::move(system_files),
      .merge_rule = get_opt<std::string>(vm, "merge-rule"),
      .input_directory = get_opt<std::string>(vm, "input-directory"),
      .input_format = get_opt<std::string>(vm, "input-format"),
      .output_directory = get_opt<std::string>(vm, "output-directory"),
      .output_format = get_opt<std::string>(vm, "output-format"),
      .output_compression = get_opt<std::string>(vm, "output-compression"),
      .use_single_bus = get_opt<bool>(vm, "use-single-bus"),
      .use_kirchhoff = get_opt<bool>(vm, "use-kirchhoff"),
      .lp_file = get_opt<std::string>(vm, "lp-file"),
      .lp_format = get_opt<std::string>(vm, "lp-format"),
      .matrix_eps = get_opt<double>(vm, "matrix-eps"),
      .lp_only = get_opt<bool>(vm, "lp-only"),
      .check_options = get_opt<bool>(vm, "check-options"),
      .list_ampl_options = get_opt<bool>(vm, "list-ampl-options"),
      .lp_scales = get_opt<std::string>(vm, "lp-scales"),
      .lp_debug = get_opt<bool>(vm, "lp-debug"),
      .lp_error = get_opt<bool>(vm, "lp-error"),
      .lp_compression = get_opt<std::string>(vm, "lp-compression"),
      .lp_coeff_ratio_threshold = get_opt<double>(vm, "lp-coeff-ratio"),
      .json_file = get_opt<std::string>(vm, "json-file"),
      .print_stats = get_opt<bool>(vm, "stats"),
      .trace_log = get_opt<std::string>(vm, "trace-log"),
      .async_logger = [&vm]() -> std::optional<bool>
      {
        // `--no-async-logger` (pure flag) is authoritative when set —
        // it forces sync mode regardless of `--async-logger=...`.
        if (vm.contains("no-async-logger")) {
          return false;
        }
        return get_opt<bool>(vm, "async-logger");
      }(),
      .log_async_policy = get_opt<std::string>(vm, "log-async-policy"),
      .log_flush_interval = get_opt<double>(vm, "log-flush-interval"),
      .lp_dump_backward = get_opt<std::string>(vm, "lp-dump-backward"),
      .fcut_log = get_opt<bool>(vm, "fcut-log"),
      .run_manifest = get_opt<bool>(vm, "manifest"),
      .deterministic = get_opt<bool>(vm, "deterministic"),
      .policy_file = get_opt<std::string>(vm, "policy"),
      .input_verify = get_opt<std::string>(vm, "input-verify"),
      .output_cert = get_opt<std::string>(vm, "output-cert"),
      .decrypt_key_file = get_opt<std::string>(vm, "decrypt-key-file"),
      .bidder_keys_dir = get_opt<std::string>(vm, "bidder-keys-dir"),
      .encrypt_outputs = get_opt<bool>(vm, "encrypt-outputs"),
      .cut_directory = get_opt<std::string>(vm, "cut-directory"),
      .log_directory = get_opt<std::string>(vm, "log-directory"),
      .sddp_max_iterations = get_opt<int>(vm, "sddp-max-iterations"),
      .sddp_min_iterations = get_opt<int>(vm, "sddp-min-iterations"),
      .sddp_convergence_tol = get_opt<double>(vm, "sddp-convergence-tol"),
      .sddp_elastic_penalty = get_opt<double>(vm, "sddp-elastic-penalty"),
      .sddp_elastic_mode = get_opt<std::string>(vm, "sddp-elastic-mode"),
      .constraint_mode = get_opt<std::string>(vm, "constraint-mode"),
      .sddp_num_apertures = get_opt<int>(vm, "sddp-num-apertures"),
      .sddp_aperture_chunk_mode =
          get_opt<std::string>(vm, "aperture-chunk-mode"),
      .sddp_aperture_chunk_size =
          get_opt<std::string>(vm, "aperture-chunk-size")
              .and_then([](const std::string& s)
                        { return parse_aperture_chunk_size(s); }),
      .sddp_aperture_failure_dump =
          get_opt<std::string>(vm, "aperture-failure-dump"),
      .sddp_aperture_failure_dump_max =
          get_opt<int>(vm, "aperture-failure-dump-max"),
      .sddp_aperture_rescue = get_opt<std::string>(vm, "aperture-rescue"),
      .sddp_aperture_timeout_retry =
          get_opt<std::string>(vm, "aperture-timeout-retry"),
      .sddp_infeasibility_dump_after =
          get_opt<int>(vm, "infeasibility-dump-after"),
      .sddp_hot_start = get_opt<bool>(vm, "hot-start"),
      .recover = get_opt<bool>(vm, "recover"),
      // Prefer the new `--memory-saving` name; fall back to the
      // deprecated `--low-memory` alias for backward compatibility.
      .memory_saving =
          get_opt<std::string>(vm, "memory-saving")
              .or_else([&] { return get_opt<std::string>(vm, "low-memory"); }),
      .memory_checksum = get_opt<bool>(vm, "memory-checksum"),
      .memory_limit = get_opt<std::string>(vm, "memory-limit"),
      .memory_quota = get_opt<double>(vm, "memory-quota"),
      .swap_limit = get_opt<std::string>(vm, "swap-limit"),
      .swap_growth = get_opt<std::string>(vm, "swap-growth"),
      .sddp_cpu_factor =
          get_opt<double>(vm, "cpu-factor")
              .or_else([&] { return get_opt<double>(vm, "sddp-cpu-factor"); }),
      .cpu_quota = get_opt<double>(vm, "cpu-quota"),
      .build_mode = get_opt<std::string>(vm, "build-mode"),
      .write_out = get_opt<std::string>(vm, "write-out"),
      .signal_handling = get_opt<std::string>(vm, "signal-handling"),
      .solver = get_opt<std::string>(vm, "solver"),
      .algorithm = [&]() -> std::optional<LPAlgo>
      {
        if (const auto raw = get_opt<std::string>(vm, "algorithm")) {
          return parse_lp_algorithm(*raw);
        }
        return std::nullopt;
      }(),
      .threads = get_opt<int>(vm, "threads"),
      .no_scale = get_opt<bool>(vm, "no-scale"),
      .lp_reduction = get_opt<bool>(vm, "lp-reduction"),
      .no_lp_reduction = get_opt<bool>(vm, "no-lp-reduction"),
      .allow_oversupply = get_opt<bool>(vm, "allow-oversupply"),
      .no_line_losses = get_opt<bool>(vm, "no-line-losses"),
      .no_mip = get_opt<bool>(vm, "no-mip"),
      .naming_dialect = get_opt<std::string>(vm, "naming-dialect"),
      .lp_label_style = get_opt<std::string>(vm, "lp-label-style"),
      .pricing_mode = get_opt<std::string>(vm, "pricing-mode"),
      .price_convention = get_opt<std::string>(vm, "price-convention"),
      .mip_gap = get_opt<double>(vm, "mip-gap"),
      .time_limit = get_opt<double>(vm, "time-limit"),
      .mip_start_enable = get_opt<bool>(vm, "mip-start"),
      .root_basis_cache_file = get_opt<std::string>(vm, "root-basis-cache"),
      .set_options = vm.contains("set")
          ? vm["set"].as<std::vector<std::string>>()
          : std::vector<std::string> {},
  };
}

// ── Config file support ────────────────────────────────────────────────────

/// Parse a whole config-file value as a number of type @p T (surrounding
/// blanks allowed, trailing garbage rejected — `std::stoi("4x")` used to
/// return 4).  Nullopt when it is not a valid @p T.
template<typename T>
[[nodiscard]] std::optional<T> parse_conf_number(std::string_view text)
{
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  if (!text.empty() && text.front() == '+') {
    text.remove_prefix(1);
  }
  T value {};
  const auto* const end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (text.empty() || ec != std::errc {} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

/**
 * @brief Load a MainOptions from the `[gtopt]` section of a config file.
 *
 * Extracts values from the `[gtopt]` section (and the per-solver
 * `[solver.<name>]` sections) of @p config_path.  Keys use kebab-case
 * matching the CLI flag names (e.g. `output-format`,
 * `sddp-max-iterations`).  Explicit-path entry point: no environment /
 * CWD / HOME lookup, so it can be unit tested with a fixture file.
 *
 * @param config_path Config file to read; an empty path yields defaults.
 * @return MainOptions with fields populated from the config file.
 *         Fields not present in the config file remain as nullopt.
 */
[[nodiscard]] inline MainOptions load_gtopt_config_from(
    const std::filesystem::path& config_path)
{
  MainOptions opts;
  opts.from_config_file = true;

  if (config_path.empty()) {
    return opts;
  }

  const auto ini = parse_ini_file(config_path);
  const auto it = ini.find("gtopt");
  if (it == ini.end()) {
    return opts;
  }

  const auto& section = it->second;
  const auto file = config_path.string();

  // Every key looked up is recorded; whatever else the section holds is
  // reported as unknown below (one warning per key, naming file, section
  // and key).  Only gtopt's own sections are checked — the Python tools'
  // sections ([global], [run_gtopt], ...) are not ours to judge.
  std::set<std::string, std::less<>> seen;
  const auto bad_value = [&file](std::string_view sec,
                                 std::string_view key,
                                 std::string_view value,
                                 std::string_view what)
  {
    SPDLOG_WARN("{}: [{}] {} = '{}' is not a valid {} (ignored)",
                file,
                sec,
                key,
                value,
                what);
  };

  // Helper: get string value if present
  auto get_str = [&](const std::string& key) -> std::optional<std::string>
  {
    seen.insert(key);
    if (const auto kv = section.find(key); kv != section.end()) {
      if (!kv->second.empty()) {
        return kv->second;
      }
    }
    return std::nullopt;
  };

  // Helper: get bool value if present
  auto get_bool = [&](const std::string& key) -> std::optional<bool>
  {
    seen.insert(key);
    if (const auto kv = section.find(key); kv != section.end()) {
      const auto& v = kv->second;
      if (v == "true" || v == "1" || v == "yes" || v == "on") {
        return true;
      }
      if (v == "false" || v == "0" || v == "no" || v == "off") {
        return false;
      }
      bad_value("gtopt", key, v, "boolean (true/false/yes/no/1/0)");
    }
    return std::nullopt;
  };

  // Helper: get int value if present
  auto get_int = [&](const std::string& key) -> std::optional<int>
  {
    seen.insert(key);
    if (const auto kv = section.find(key); kv != section.end()) {
      if (const auto v = parse_conf_number<int>(kv->second)) {
        return v;
      }
      bad_value("gtopt", key, kv->second, "integer");
    }
    return std::nullopt;
  };

  // Helper: get double value if present
  auto get_dbl = [&](const std::string& key) -> std::optional<double>
  {
    seen.insert(key);
    if (const auto kv = section.find(key); kv != section.end()) {
      if (const auto v = parse_conf_number<double>(kv->second)) {
        return v;
      }
      bad_value("gtopt", key, kv->second, "number");
    }
    return std::nullopt;
  };

  // I/O directories / formats
  opts.input_directory = get_str("input-directory");
  opts.input_format = get_str("input-format");
  opts.output_directory = get_str("output-directory");
  opts.output_format = get_str("output-format");
  opts.output_compression = get_str("output-compression");

  // Modelling flags
  opts.use_single_bus = get_bool("use-single-bus");
  opts.use_kirchhoff = get_bool("use-kirchhoff");

  // LP options
  opts.lp_file = get_str("lp-file");
  opts.lp_format = get_str("lp-format");
  opts.matrix_eps = get_dbl("matrix-eps");
  opts.lp_only = get_bool("lp-only");
  opts.lp_scales = get_str("lp-scales");
  opts.lp_debug = get_bool("lp-debug");
  opts.lp_error = get_bool("lp-error");
  opts.lp_compression = get_str("lp-compression");
  opts.lp_coeff_ratio_threshold = get_dbl("lp-coeff-ratio");

  // Debug / output
  opts.json_file = get_str("json-file");
  opts.print_stats = get_bool("stats");
  opts.trace_log = get_str("trace-log");
  opts.async_logger = get_bool("async-logger");
  opts.log_async_policy = get_str("log-async-policy");
  opts.log_flush_interval = get_dbl("log-flush-interval");
  opts.lp_dump_backward = get_str("lp-dump-backward");
  opts.fcut_log = get_bool("fcut-log");

  // SDDP directories
  opts.cut_directory = get_str("cut-directory");
  opts.log_directory = get_str("log-directory");

  // SDDP tuning
  opts.sddp_max_iterations = get_int("sddp-max-iterations");
  opts.sddp_min_iterations = get_int("sddp-min-iterations");
  opts.sddp_convergence_tol = get_dbl("sddp-convergence-tol");
  opts.sddp_elastic_penalty = get_dbl("sddp-elastic-penalty");
  opts.sddp_elastic_mode = get_str("sddp-elastic-mode");
  opts.constraint_mode = get_str("constraint-mode");
  opts.sddp_num_apertures = get_int("sddp-num-apertures");
  opts.sddp_aperture_chunk_mode = get_str("aperture-chunk-mode");
  // aperture-chunk-size accepts "auto" (→0) or an integer literal.
  if (const auto s = get_str("aperture-chunk-size")) {
    opts.sddp_aperture_chunk_size = parse_aperture_chunk_size(*s);
    if (!opts.sddp_aperture_chunk_size) {
      bad_value("gtopt", "aperture-chunk-size", *s, "integer or auto");
    }
  }
  opts.sddp_aperture_failure_dump = get_str("aperture-failure-dump");
  opts.sddp_aperture_failure_dump_max = get_int("aperture-failure-dump-max");
  opts.sddp_aperture_rescue = get_str("aperture-rescue");
  opts.sddp_aperture_timeout_retry = get_str("aperture-timeout-retry");
  opts.sddp_infeasibility_dump_after = get_int("infeasibility-dump-after");
  // Prefer the new key; fall back to the deprecated `low-memory` alias.
  opts.memory_saving = get_str("memory-saving");
  seen.insert("low-memory");
  if (!opts.memory_saving) {
    opts.memory_saving = get_str("low-memory");
  }
  opts.memory_checksum = get_bool("memory-checksum");
  opts.memory_limit = get_str("memory-limit");
  opts.memory_quota = get_dbl("memory-quota");
  opts.swap_limit = get_str("swap-limit");
  opts.swap_growth = get_str("swap-growth");
  opts.sddp_cpu_factor = get_dbl("cpu-factor");
  seen.insert("sddp-cpu-factor");
  if (!opts.sddp_cpu_factor) {
    opts.sddp_cpu_factor = get_dbl("sddp-cpu-factor");
  }
  opts.cpu_quota = get_dbl("cpu-quota");
  opts.build_mode = get_str("build-mode");
  opts.write_out = get_str("write-out");
  opts.signal_handling = get_str("signal-handling");

  // Solver
  opts.solver = get_str("solver");
  if (const auto raw = get_str("algorithm")) {
    try {
      opts.algorithm = parse_lp_algorithm(*raw);
    } catch (...) {
      bad_value("gtopt", "algorithm", *raw, "LP algorithm");
    }
  }
  opts.threads = get_int("threads");

  for (const auto& [key, value] : section) {
    if (!seen.contains(key)) {
      SPDLOG_WARN("{}: [gtopt] unknown key '{}' (ignored)", file, key);
    }
  }

  // Per-solver configuration: [solver.cplex], [solver.highs], [solver.clp]
  for (const auto& [sec_name, sec_map] : ini) {
    if (!sec_name.starts_with("solver.")) {
      continue;
    }
    const auto solver_name = sec_name.substr(7);  // strip "solver."
    if (solver_name.empty()) {
      continue;
    }

    // Helper lambdas bound to this section (lookups recorded, see above)
    std::set<std::string, std::less<>> sv_seen;
    auto sv_str = [&](const std::string& key) -> std::optional<std::string>
    {
      sv_seen.insert(key);
      if (const auto kv = sec_map.find(key); kv != sec_map.end()) {
        if (!kv->second.empty()) {
          return kv->second;
        }
      }
      return std::nullopt;
    };
    auto sv_int = [&](const std::string& key) -> std::optional<int>
    {
      sv_seen.insert(key);
      if (const auto kv = sec_map.find(key); kv != sec_map.end()) {
        if (const auto v = parse_conf_number<int>(kv->second)) {
          return v;
        }
        bad_value(sec_name, key, kv->second, "integer");
      }
      return std::nullopt;
    };
    auto sv_dbl = [&](const std::string& key) -> std::optional<double>
    {
      sv_seen.insert(key);
      if (const auto kv = sec_map.find(key); kv != sec_map.end()) {
        if (const auto v = parse_conf_number<double>(kv->second)) {
          return v;
        }
        bad_value(sec_name, key, kv->second, "number");
      }
      return std::nullopt;
    };
    auto sv_bool = [&](const std::string& key) -> std::optional<bool>
    {
      sv_seen.insert(key);
      if (const auto kv = sec_map.find(key); kv != sec_map.end()) {
        const auto& v = kv->second;
        if (v == "true" || v == "1" || v == "yes") {
          return true;
        }
        if (v == "false" || v == "0" || v == "no") {
          return false;
        }
        bad_value(sec_name, key, v, "boolean (true/false/yes/no/1/0)");
      }
      return std::nullopt;
    };

    SolverOptions sopts;
    if (const auto raw = sv_str("algorithm")) {
      try {
        sopts.algorithm = parse_lp_algorithm(*raw);
      } catch (...) {
        bad_value(sec_name, "algorithm", *raw, "LP algorithm");
      }
    }
    if (const auto v = sv_int("threads")) {
      sopts.threads = *v;
    }
    if (const auto v = sv_bool("presolve")) {
      sopts.presolve = *v;
    }
    sopts.optimal_eps = sv_dbl("optimal-eps");
    sopts.feasible_eps = sv_dbl("feasible-eps");
    sopts.barrier_eps = sv_dbl("barrier-eps");
    if (const auto v = sv_int("log-level")) {
      sopts.log_level = *v;
    }
    sopts.time_limit = sv_dbl("time-limit");
    if (const auto raw = sv_str("scaling")) {
      sopts.scaling = enum_from_name<SolverScaling>(*raw);
      if (!sopts.scaling) {
        bad_value(sec_name, "scaling", *raw, "solver scaling");
      }
    }
    if (const auto v = sv_int("max-fallbacks")) {
      sopts.max_fallbacks = *v;
    }

    for (const auto& [key, value] : sec_map) {
      if (!sv_seen.contains(key)) {
        SPDLOG_WARN("{}: [{}] unknown key '{}' (ignored)", file, sec_name, key);
      }
    }

    opts.solver_configs[solver_name] = sopts;
  }

  return opts;
}

/**
 * @brief Load a MainOptions from the `[gtopt]` section of `.gtopt.conf`.
 *
 * Reads the config file found by @c find_config_file() (`$GTOPT_CONFIG`,
 * then `~/.gtopt.conf`; the current directory is not searched) via
 * @c load_gtopt_config_from().
 */
[[nodiscard]] inline MainOptions load_gtopt_config()
{
  return load_gtopt_config_from(find_config_file());
}

/**
 * @brief Merge config-file defaults into a MainOptions struct.
 *
 * For each field in @p opts that is not set (nullopt / empty), copies
 * the value from @p defaults.  CLI-set fields are never overwritten.
 *
 * @param opts     The primary options (typically from CLI parsing).
 * @param defaults The fallback options (typically from config file).
 */
inline void merge_config_defaults(MainOptions& opts,
                                  const MainOptions& defaults)
{
  auto merge =
      []<typename T>(std::optional<T>& dst, const std::optional<T>& src)
  {
    if (!dst.has_value() && src.has_value()) {
      dst = src;
    }
  };

  merge(opts.input_directory, defaults.input_directory);
  merge(opts.input_format, defaults.input_format);
  merge(opts.output_directory, defaults.output_directory);
  merge(opts.output_format, defaults.output_format);
  merge(opts.output_compression, defaults.output_compression);
  merge(opts.use_single_bus, defaults.use_single_bus);
  merge(opts.use_kirchhoff, defaults.use_kirchhoff);
  merge(opts.lp_file, defaults.lp_file);
  merge(opts.lp_format, defaults.lp_format);
  merge(opts.matrix_eps, defaults.matrix_eps);
  merge(opts.lp_only, defaults.lp_only);
  merge(opts.lp_scales, defaults.lp_scales);
  merge(opts.lp_debug, defaults.lp_debug);
  merge(opts.lp_error, defaults.lp_error);
  merge(opts.lp_compression, defaults.lp_compression);
  merge(opts.lp_coeff_ratio_threshold, defaults.lp_coeff_ratio_threshold);
  merge(opts.json_file, defaults.json_file);
  merge(opts.print_stats, defaults.print_stats);
  merge(opts.trace_log, defaults.trace_log);
  merge(opts.async_logger, defaults.async_logger);
  merge(opts.log_async_policy, defaults.log_async_policy);
  merge(opts.log_flush_interval, defaults.log_flush_interval);
  merge(opts.lp_dump_backward, defaults.lp_dump_backward);
  merge(opts.fcut_log, defaults.fcut_log);
  merge(opts.cut_directory, defaults.cut_directory);
  merge(opts.log_directory, defaults.log_directory);
  merge(opts.sddp_max_iterations, defaults.sddp_max_iterations);
  merge(opts.sddp_min_iterations, defaults.sddp_min_iterations);
  merge(opts.sddp_convergence_tol, defaults.sddp_convergence_tol);
  merge(opts.sddp_elastic_penalty, defaults.sddp_elastic_penalty);
  merge(opts.sddp_elastic_mode, defaults.sddp_elastic_mode);
  merge(opts.constraint_mode, defaults.constraint_mode);
  merge(opts.sddp_num_apertures, defaults.sddp_num_apertures);
  merge(opts.sddp_aperture_chunk_mode, defaults.sddp_aperture_chunk_mode);
  merge(opts.sddp_aperture_chunk_size, defaults.sddp_aperture_chunk_size);
  merge(opts.sddp_aperture_failure_dump, defaults.sddp_aperture_failure_dump);
  merge(opts.sddp_aperture_failure_dump_max,
        defaults.sddp_aperture_failure_dump_max);
  merge(opts.sddp_aperture_rescue, defaults.sddp_aperture_rescue);
  merge(opts.sddp_aperture_timeout_retry, defaults.sddp_aperture_timeout_retry);
  merge(opts.sddp_infeasibility_dump_after,
        defaults.sddp_infeasibility_dump_after);
  merge(opts.memory_saving, defaults.memory_saving);
  merge(opts.memory_checksum, defaults.memory_checksum);
  merge(opts.no_scale, defaults.no_scale);
  merge(opts.lp_reduction, defaults.lp_reduction);
  merge(opts.no_lp_reduction, defaults.no_lp_reduction);
  merge(opts.allow_oversupply, defaults.allow_oversupply);
  merge(opts.no_line_losses, defaults.no_line_losses);
  merge(opts.no_mip, defaults.no_mip);
  merge(opts.naming_dialect, defaults.naming_dialect);
  merge(opts.lp_label_style, defaults.lp_label_style);
  merge(opts.pricing_mode, defaults.pricing_mode);
  merge(opts.price_convention, defaults.price_convention);
  merge(opts.mip_gap, defaults.mip_gap);
  merge(opts.time_limit, defaults.time_limit);
  merge(opts.memory_limit, defaults.memory_limit);
  merge(opts.memory_quota, defaults.memory_quota);
  merge(opts.swap_limit, defaults.swap_limit);
  merge(opts.swap_growth, defaults.swap_growth);
  merge(opts.sddp_cpu_factor, defaults.sddp_cpu_factor);
  merge(opts.cpu_quota, defaults.cpu_quota);
  merge(opts.build_mode, defaults.build_mode);
  merge(opts.write_out, defaults.write_out);
  merge(opts.signal_handling, defaults.signal_handling);
  merge(opts.solver, defaults.solver);
  merge(opts.algorithm, defaults.algorithm);
  merge(opts.threads, defaults.threads);

  // Per-solver configs: merge defaults into opts (don't overwrite existing)
  for (const auto& [name, sopts] : defaults.solver_configs) {
    if (!opts.solver_configs.contains(name)) {
      opts.solver_configs[name] = sopts;
    }
  }
}

/**
 * @brief Split config-file values into runtime-only fields and the
 *        planning-level defaults layer.
 *
 * Implements the documented precedence
 * `CLI flag > --set > planning JSON > .gtopt.conf > default`:
 *
 * - keys with no planning-JSON counterpart (`lp-file`,
 *   `lp-format`, `matrix-eps`, `json-file`, `stats`, `trace-log`,
 *   `async-logger`, `log-async-policy`, `log-flush-interval`) and the
 *   `[solver.<name>]`
 *   sections are merged into @p opts only where the CLI left them unset
 *   (`merge_config_defaults` semantics; the `[solver.<name>]` values are
 *   later overlaid UNDER the planning `solver_options`, see
 *   `prepare_matrix_options`);
 * - every other key is stored in `opts.config_defaults` and applied by
 *   `apply_config_file_defaults()` to the options the planning JSON left
 *   unset, before `--set` and the CLI flags.
 */
inline void split_config_defaults(MainOptions& opts, const MainOptions& conf)
{
  auto merge =
      []<typename T>(std::optional<T>& dst, const std::optional<T>& src)
  {
    if (!dst.has_value() && src.has_value()) {
      dst = src;
    }
  };
  merge(opts.lp_file, conf.lp_file);
  merge(opts.lp_format, conf.lp_format);
  merge(opts.matrix_eps, conf.matrix_eps);
  merge(opts.json_file, conf.json_file);
  merge(opts.print_stats, conf.print_stats);
  merge(opts.trace_log, conf.trace_log);
  merge(opts.async_logger, conf.async_logger);
  merge(opts.log_async_policy, conf.log_async_policy);
  merge(opts.log_flush_interval, conf.log_flush_interval);
  for (const auto& [name, sopts] : conf.solver_configs) {
    if (!opts.solver_configs.contains(name)) {
      opts.solver_configs[name] = sopts;
    }
  }

  auto layer = conf;
  layer.from_config_file = true;
  layer.lp_file.reset();
  layer.lp_format.reset();
  layer.matrix_eps.reset();
  layer.json_file.reset();
  layer.print_stats.reset();
  layer.trace_log.reset();
  layer.async_logger.reset();
  layer.log_async_policy.reset();
  layer.log_flush_interval.reset();
  layer.solver_configs.clear();
  layer.config_defaults.reset();
  opts.config_defaults = std::make_shared<const MainOptions>(std::move(layer));
}

/**
 * @brief Apply the `.gtopt.conf` planning-level defaults to @p planning.
 *
 * Each config-file value is applied only when the planning JSON left the
 * matching option unset, so the JSON (and afterwards `--set` and the CLI
 * flags, applied by the caller) always win over the config file.
 * Relative directories from the config file are resolved against the
 * current working directory (as they were when the config file behaved
 * like a CLI default), not against the planning JSON location.
 */
inline void apply_config_file_defaults(Planning& planning,
                                       const MainOptions& conf)
{
  auto c = conf;
  c.from_config_file = true;
  const auto& po = planning.options;
  const auto& so = po.sddp_options;
  auto drop_if_set = []<typename T, typename U>(std::optional<T>& conf_value,
                                                const std::optional<U>& json)
  {
    if (json.has_value()) {
      conf_value.reset();
    }
  };
  drop_if_set(c.input_directory, po.input_directory);
  drop_if_set(c.input_format, po.input_format);
  drop_if_set(c.output_directory, po.output_directory);
  drop_if_set(c.output_format, po.output_format);
  drop_if_set(c.output_compression, po.output_compression);
  drop_if_set(c.log_directory, po.log_directory);
  drop_if_set(c.use_single_bus, po.model_options.use_single_bus);
  drop_if_set(c.use_kirchhoff, po.model_options.use_kirchhoff);
  drop_if_set(c.lp_only, po.lp_only);
  drop_if_set(c.lp_scales, po.lp_scales);
  drop_if_set(c.lp_debug, po.lp_debug);
  drop_if_set(c.lp_error, po.lp_error);
  drop_if_set(c.lp_compression, po.lp_compression);
  drop_if_set(c.lp_coeff_ratio_threshold,
              po.lp_matrix_options.lp_coeff_ratio_threshold);
  drop_if_set(c.constraint_mode, po.constraint_mode);
  drop_if_set(c.build_mode, po.build_mode);
  drop_if_set(c.write_out, po.write_out);
  drop_if_set(c.signal_handling, po.signal_handling);
  drop_if_set(c.cut_directory, so.cut_directory);
  drop_if_set(c.fcut_log, so.fcut_log);
  drop_if_set(c.sddp_max_iterations, so.max_iterations);
  drop_if_set(c.sddp_min_iterations, so.min_iterations);
  drop_if_set(c.sddp_convergence_tol, so.convergence_tol);
  drop_if_set(c.sddp_elastic_penalty, so.elastic_penalty);
  drop_if_set(c.sddp_elastic_mode, so.elastic_mode);
  drop_if_set(c.sddp_num_apertures, so.num_apertures);
  drop_if_set(c.sddp_aperture_chunk_mode, so.aperture_chunk_mode);
  drop_if_set(c.sddp_aperture_chunk_size, so.aperture_chunk_size);
  drop_if_set(c.sddp_aperture_failure_dump, so.aperture_failure_dump);
  drop_if_set(c.sddp_aperture_failure_dump_max, so.aperture_failure_dump_max);
  drop_if_set(c.sddp_aperture_rescue, so.aperture_rescue);
  drop_if_set(c.sddp_aperture_timeout_retry, so.aperture_timeout_retry);
  drop_if_set(c.sddp_infeasibility_dump_after, so.infeasibility_dump_after);
  drop_if_set(c.memory_saving, so.low_memory_mode);
  drop_if_set(c.memory_checksum, so.memory_checksum);
  drop_if_set(c.memory_limit, so.pool_memory_limit_mb);
  drop_if_set(c.memory_quota, so.pool_memory_limit_mb);
  drop_if_set(c.swap_limit, so.pool_max_process_swap_mb);
  drop_if_set(c.swap_growth, so.pool_swap_growth_mb);
  drop_if_set(c.sddp_cpu_factor, so.pool_cpu_factor);
  if (po.solver_options.algorithm != LPAlgo::default_algo) {
    c.algorithm.reset();
  }
  if (po.solver_options.threads != 0) {
    c.threads.reset();
  }

  for (auto* dir :
       {
           &c.input_directory,
           &c.output_directory,
           &c.log_directory,
           &c.cut_directory,
       })
  {
    if (dir->has_value() && std::filesystem::path(**dir).is_relative()) {
      std::error_code ec;
      auto abs = std::filesystem::absolute(**dir, ec);
      if (!ec) {
        *dir = abs.lexically_normal().string();
      }
    }
  }

  apply_cli_options(planning, c);
  // `solver` maps to the planning pin `lp_matrix_options.solver_name`
  // (below `--solver`, above $GTOPT_SOLVER / plugin priority).
  if (c.solver && !c.solver->empty()
      && planning.options.lp_matrix_options.solver_name.empty())
  {
    planning.options.lp_matrix_options.solver_name = *c.solver;
  }
  if (c.lp_only) {
    planning.options.lp_only = c.lp_only;
  }
  if (c.lp_scales) {
    planning.options.lp_scales =
        require_enum<LpScalesLevel>("lp-scales", *c.lp_scales);
  }
}

}  // namespace gtopt
