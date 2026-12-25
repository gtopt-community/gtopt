/**
 * @file      gtopt_cli.cpp
 * @brief     Command-line front end of the gtopt standalone binary
 * @date      2026-11-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Moved out of `standalone/source/main.cpp` so the argument parsing, the
 * informational sub-commands and the exit-code mapping can be unit
 * tested in-process (see test/source/test_gtopt_cli.cpp).
 */

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/build_info.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/check_solvers.hpp>
#include <gtopt/closed_runtime.hpp>
#include <gtopt/config_file.hpp>
#include <gtopt/exit_code.hpp>
#include <gtopt/gtopt_cli.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/install_manifest.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json_schema.hpp>
#include <gtopt/kappa_mode.hpp>
#include <gtopt/log_async.hpp>
#include <gtopt/log_redact.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/merge_by_uid.hpp>
#include <gtopt/mps_reader.hpp>
#include <gtopt/names_registry.hpp>
#include <gtopt/nlp_registry.hpp>
#include <gtopt/option_registry.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/plugin_check_default.hpp>
#include <gtopt/resolve_planning_args.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/sealed_loader.hpp>
#include <gtopt/sealed_mode.hpp>
#include <gtopt/security_checks.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/unit_registry.hpp>
#include <spdlog/cfg/argv.h>
#include <spdlog/cfg/env.h>
#include <spdlog/sinks/stdout_color_sinks.h>

namespace gtopt
{

void print_cli_help(std::ostream& out, const cli::options_description& desc)
{
  out << desc << '\n';
  out << R"(Examples
========

  Run a planning JSON file (default: monolithic, multi-bus, all auto):
    gtopt case.json

  Run on a directory ('case_dir/case_dir.json' is auto-detected):
    gtopt case_dir/

  SDDP with the compressed memory mode (releases solver between phases,
  keeps a compressed flat-LP snapshot for fast reconstruct):
    gtopt case.json --memory-saving compress

  Single-bus (copper-plate) mode — ignores all line limits:
    gtopt case.json --set model_options.use_single_bus=true

  Skip Kirchhoff voltage-law constraints (DC OPF only):
    gtopt case.json --set model_options.use_kirchhoff=false

  Pick a specific LP/MIP backend:
    gtopt case.json --solver cplex
    gtopt case.json --solver highs

  Validate input + build the LP without solving (fast schema /
  feasibility check; emits 'Validation: …' warnings + errors):
    gtopt case.json --lp-only

  Suppress all log output to stdout (logs still land in the per-run
  '<output>/logs/gtopt_N.log' file when stdout is non-interactive):
    gtopt case.json --quiet

  Override scalar fields via --set (dotted path, repeatable; values
  are auto-typed bool/int/double/string).  Example: pin SDDP threads
  and disable Kirchhoff in one shot:
    gtopt case.json --set sddp_options.forward_solver_options.threads=8 \
                    --set model_options.use_kirchhoff=false

  Save the merged planning JSON for inspection:
    gtopt case.json --json-file merged_case.json

  Save the assembled LP for solver-side inspection:
    gtopt case.json --lp-file model

  Tighten / loosen SDDP convergence:
    gtopt case.json --set sddp_options.max_iterations=200 \
                    --set sddp_options.convergence_tol=1e-5

  MIP-aware solve with a 1 % gap target and 10-minute wall-clock cap:
    gtopt case.json --mip-gap 0.01 --time-limit 600

  Quick LP-only smoke test on a MIP case (relaxes commitment binaries
  to continuous; gives a lower bound on the true MIP optimum):
    gtopt case.json --no-mip

  Enforce a naming dialect on input + output JSON (warns on
  cross-dialect aliases at parse time, renames canonical keys to the
  dialect's aliases at write time):
    gtopt case.json --naming-dialect plp

  Discover what aliases / units each dialect uses (no run, just
  prints the registry table — pipe to grep / awk to filter):
    gtopt --list-dialects
    gtopt --list-dialects plexos

  Dump the JSON Schema of the input options model (no run; pipe to a
  schema validator or save for editor autocompletion):
    gtopt --json-schema
    gtopt --json-schema options

Outputs
=======

By default gtopt writes its results, logs, and traces under the
configured output directory.  A directory given on the command line
(--set output_directory=<dir>) is relative to the current directory;
options.output_directory in the planning JSON is relative to the JSON
file's directory; the default is 'output' next to the JSON file, or
'results' inside the case directory when gtopt is given a directory
('gtopt case/').  The layout is:

  <output_directory>/                 results: per-element parquet/csv
                    /solution.csv     scalar solve summary (status,
                                      objective, kappa, per-(scene,
                                      phase) breakdown)
                    /Generator/       generation_sol.parquet, etc.
                    /Bus/             balance_dual.parquet (LMPs), etc.
                    /Reservoir/       efin_sol, …
                    /cuts/            saved Benders cuts (SDDP only)
                    /logs/            per-run log files (see below)

  <output_directory>/logs/gtopt_N.log     INFO/WARN log of run #N
                        /trace_N.log      trace-level log of run #N
                        /error_*.lp[.zst] LP debug files when a
                                          solve goes infeasible

The log directory can be moved with --set log_directory=<dir> (or
options.log_directory in the planning JSON); an explicit value is
used as given (relative to the current directory).

The 'N' suffix is shared between gtopt_N.log and trace_N.log of the
same run (next free integer not present in the directory), so you
can pair the two by suffix when investigating an issue across runs.

When stdout is interactive (a TTY), spdlog also prints INFO+ to the
terminal in addition to writing the log file.  When stdout is
non-interactive (piped, redirected, or run via run_gtopt / CI),
stdout is suppressed entirely and the log file is the canonical
record — `--quiet` further silences the log file too.
)";
}

namespace
{

/// Load errors that are integrity-check refusals (`k_plugin_refused_marker`).
[[nodiscard]] std::vector<std::string> refused_load_errors(
    const std::vector<std::string>& errors)
{
  std::vector<std::string> refused;
  std::ranges::copy_if(errors,
                       std::back_inserter(refused),
                       [](const std::string& e)
                       { return e.contains(k_plugin_refused_marker); });
  return refused;
}

/// The "Refused plugins:" section (nothing when no plugin was refused).
/// Printed whether or not any plugin loaded: when every plugin found was
/// refused it is the only explanation of why no solver is available.
void print_refused_plugins(std::ostream& out,
                           const std::vector<std::string>& errors)
{
  const auto refused = refused_load_errors(errors);
  if (!refused.empty()) {
    out << "\nRefused plugins:\n";
    for (const auto& e : refused) {
      out << "  " << e << '\n';
    }
  }
}

/// Identity of every loaded plugin: path, ELF build-id vs manifest, build
/// tag vs this binary, and per solver the compiled/runtime library version
/// and the solver library actually loaded.  Printed after a blank line so
/// parsers of the name block above stop before it.
void print_plugin_details(std::ostream& out, const SolverRegistry& registry)
{
  const auto host_tag = build_info().build_tag;
  out << "\nPlugin details:\n";
  for (const auto& rep : registry.plugin_reports()) {
    out << std::format("  {}: {}\n", rep.plugin_name, rep.path.string());
    std::string sha_text = rep.sha256;
    if (sha_text.empty()) {
      sha_text = rep.sha256_skipped ? "not computed (security checks light)"
                                    : "unreadable";
    }
    out << std::format("    sha256     {}\n", sha_text);
    out << std::format("    build-id   {} (manifest: {})\n",
                       rep.build_id.empty() ? std::string("none")
                                            : short_build_id(rep.build_id),
                       rep.build_id_check.status);
    out << std::format(
        "    build tag  {} ({})\n",
        rep.build_tag.empty() ? std::string("none") : rep.build_tag,
        rep.build_tag_check.verdict == IntegrityVerdict::ok
            ? std::string("matches this binary")
            : std::format(
                  "{}; this binary {}", rep.build_tag_check.status, host_tag));
    for (const auto& lib : rep.solvers) {
      if (!lib.library_description.empty()) {
        out << std::format(
            "    {:<10} {}\n", lib.solver, lib.library_description);
        out << std::format("    {:<10} {}\n", "", describe_solver_library(lib));
      } else {
        out << std::format(
            "    {:<10} {}\n", lib.solver, describe_solver_library(lib));
      }
    }
  }
  print_refused_plugins(out, registry.load_errors());
  // Solvers dropped by the validation probe, with the reason:
  // otherwise a solver missing from the list above is unexplained.
  bool header = false;
  for (const auto& e : registry.load_errors()) {
    if (e.contains(k_plugin_refused_marker)) {
      continue;
    }
    if (!header) {
      out << "\nPlugin load errors:\n";
      header = true;
    }
    out << "  " << e << '\n';
  }
}

/// While alive, the default logger writes to stderr only, at warn level
/// (trace with `--verbose`; off when logging is off); the previous
/// default logger is restored on exit (in-process callers, the tests).
class VersionLogScope
{
public:
  explicit VersionLogScope(bool verbose)
      : m_previous_(spdlog::default_logger())
  {
    const auto current =
        m_previous_ ? m_previous_->level() : spdlog::level::info;
    const auto level =
        verbose ? spdlog::level::trace : std::max(current, spdlog::level::warn);
    auto sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    sink->set_formatter(make_log_formatter("gtopt: [%l] %v"));
    const auto logger = std::make_shared<spdlog::logger>(
        "gtopt_version", spdlog::sink_ptr {std::move(sink)});
    logger->set_level(level);
    logger->flush_on(spdlog::level::trace);
    install_default_logger(logger);
  }

  VersionLogScope(const VersionLogScope&) = delete;
  VersionLogScope(VersionLogScope&&) = delete;
  VersionLogScope& operator=(const VersionLogScope&) = delete;
  VersionLogScope& operator=(VersionLogScope&&) = delete;

  ~VersionLogScope()
  {
    if (m_previous_) {
      install_default_logger(m_previous_);
    }
  }

private:
  std::shared_ptr<spdlog::logger> m_previous_;
};

}  // namespace

std::string describe_solver_libraries(const SolverRegistry& registry)
{
  std::string out = "LP solver libraries:\n";
  bool any = false;
  for (const auto& rep : registry.plugin_reports()) {
    if (!std::ranges::contains(k_version_solver_plugins, rep.plugin_name)) {
      continue;
    }
    for (const auto& lib : rep.solvers) {
      out +=
          std::format("  {:<10} {}\n", lib.solver, solver_library_summary(lib));
      any = true;
    }
  }
  if (!any) {
    out += "  none loaded (gtopt --solvers shows why)\n";
  }
  out += "  (run `gtopt --solvers` for all solver libraries)\n";
  return out;
}

int print_linear_solvers(std::ostream& out)
{
  out << "Sparse LU backends (ac_check_linear_solver):\n";
  for (const auto& b : sparse_lu::available_backends()) {
    out << std::format("  {:<8} {:<10} {:<9} {}\n",
                       sparse_lu::backend_name(b.backend),
                       b.available ? "available" : "missing",
                       b.version,
                       b.available ? b.location : b.note);
    out << std::format("           license: {}\n", b.license);
  }
  out << "  auto: see docs/planning-options.md (ac_check_linear_solver)\n";
  return 0;
}

int print_available_solvers(std::ostream& out)
{
  auto& registry = SolverRegistry::instance();
  registry.load_all_plugins();
  const auto solvers = registry.available_solvers();
  if (solvers.empty()) {
    const auto& errors = registry.load_errors();
    const auto refused = refused_load_errors(errors);
    if (refused.empty()) {
      out << "No LP solver plugins found.\n\n";
    } else {
      out << "No LP solver available: every solver plugin found was "
             "refused.\n\n";
    }
    out << "Search directories:\n";
    for (const auto& dir : registry.searched_directories()) {
      out << "  " << dir << '\n';
    }
    std::vector<std::string> other;
    std::ranges::copy_if(errors,
                         std::back_inserter(other),
                         [](const std::string& e)
                         { return !e.contains(k_plugin_refused_marker); });
    if (!other.empty()) {
      out << "\nPlugin load errors:\n";
      for (const auto& err : other) {
        out << "  " << err << '\n';
      }
    }
    print_refused_plugins(out, errors);
    out << "\nHints:\n";
    if (refused.empty()) {
      out << "  - Set GTOPT_PLUGIN_DIR to the directory containing solver "
             "plugin libraries (outside this gtopt's install or build tree "
             "it also needs --allow-external-plugins)\n"
          << "  - Ensure solver plugins (osi and/or highs) are installed\n"
          << "  - Install COIN-OR (coinor-libcbc-dev) for CLP/CBC support\n"
          << "  - Install HiGHS for HiGHS support\n";
    }
    out << "  - Plugins from another build or a stale install are refused "
           "in plugin check mode 'error'; rebuild/reinstall them, or use "
           "--plugin-check=warning to load them anyway\n";
  } else {
    // Keep this block one bare name per line: scripts parse it.
    out << "Available LP solvers:\n";
    for (const auto& s : solvers) {
      out << "  " << s << '\n';
    }
    print_plugin_details(out, registry);
  }
  print_nlp_solvers(out);  // AC-OPF NLP plugins (kind nlp)
  const auto [mode, source] = SolverRegistry::effective_plugin_check();
  out << '\n' << describe_plugin_check(mode, source) << '\n';
  out << effective_security_checks().describe() << '\n';
  out << "Solver-library full hash (GTOPT_SOLVER_LIB_FULL_HASH): "
      << (k_solver_lib_full_hash
              ? "on (the SHA-256 of each loaded solver library is verified)"
              : "off (build-id only)")
      << '\n';
  if (sealed::active()) {
    const auto& trusted = sealed::running_trusted_files();
    out << "Sealed gtopt: plugins load only after verification against "
        << (trusted ? std::format("the install manifest {} (signature: {})",
                                  trusted->manifest.string(),
                                  trusted->signature)
                    : std::format("a signed install manifest; none usable: {}",
                                  trusted.error()))
        << '\n';
  }
  // --plugin-trust strict: any failed plugin check is fatal.
  if (const auto strict = registry.strict_trust_failure(); !strict.empty()) {
    out << "\nERROR: " << strict << '\n';
    return 2;
  }
  return 0;
}

int run_check_solvers_command(std::string_view solver,
                              bool verbose,
                              std::ostream& out,
                              std::ostream& err)
{
  auto& registry = SolverRegistry::instance();
  // --plugin-trust strict: any failed plugin check is fatal.
  registry.load_all_plugins();
  if (const auto strict = registry.strict_trust_failure(); !strict.empty()) {
    err << "ERROR: " << strict << '\n';
    return 2;
  }
  if (solver.empty()) {
    // Run tests against every available solver.
    return check_all_solvers(verbose);
  }
  // Run tests against the specified solver only.
  if (!registry.has_solver(solver)) {
    const auto avail = registry.available_solvers();
    err << "ERROR: solver '" << solver << "' not available.\n";
    if (!avail.empty()) {
      err << "Available:";
      for (const auto& s : avail) {
        err << ' ' << s;
      }
      err << '\n';
    }
    return 1;
  }
  const auto report = run_solver_tests(solver, verbose);
  for (const auto& r : report.results) {
    const char* mark = r.passed ? "✓" : "✗";
    out << std::format("  {} {:<30} {:.3f}s", mark, r.name, r.duration_s);
    if (!r.passed && !r.detail.empty()) {
      out << "\n    " << r.detail;
    }
    out << '\n';
  }
  out << std::format(
      "\n  {} passed, {} failed\n", report.n_passed(), report.n_failed());
  return report.passed() ? 0 : 1;
}

int run_solve_mps_command(const std::filesystem::path& file,
                          std::string_view solver,
                          const SolverOptions& options,
                          std::ostream& out,
                          std::ostream& err)
{
  auto& registry = SolverRegistry::instance();
  registry.load_all_plugins();
  if (const auto strict = registry.strict_trust_failure(); !strict.empty()) {
    err << "ERROR: " << strict << '\n';
    return exit_code::usage;
  }
  std::string name {solver};
  if (name.empty()) {
    try {
      name = registry.default_solver();
    } catch (const std::exception& e) {
      err << "ERROR: " << e.what() << '\n';
      return exit_code::usage;
    }
  }
  if (!registry.has_solver(name)) {
    err << std::format("ERROR: solver '{}' not available\n", name);
    return exit_code::usage;
  }
  const auto model = read_mps(file);
  if (!model) {
    err << "ERROR: " << model.error() << '\n';
    return exit_code::input_error;
  }
  // A MIP on an LP-only solver is a bad --solver choice for this file:
  // a usage error (2), refused before any solve — not a solver failure.
  if (model->is_mip() && !registry.supports_mip(name)) {
    err << std::format(
        "ERROR: solver '{}' is LP-only and cannot solve the MIP {} ({} "
        "integer column(s)); pick a MIP solver with --solver\n",
        name,
        file.string(),
        model->int_cols.size());
    return exit_code::usage;
  }
  out << std::format("file: {}\n", file.string());
  out << std::format("problem: {} {} rows={} cols={} nnz={} integers={}\n",
                     model->name.empty() ? "-" : model->name,
                     model->is_mip() ? "MIP" : "LP",
                     model->nrows(),
                     model->ncols(),
                     model->matind.size(),
                     model->int_cols.size());
  const auto result = solve_mps(*model, name, options);
  if (!result) {
    err << "ERROR: " << result.error() << '\n';
    return exit_code::solver_failure;
  }
  out << std::format("solver: {}\n", result->solver);
  out << std::format("status: {}\n", result->status);
  if (result->objective) {
    out << std::format("objective: {:.17g}\n", *result->objective);
  }
  out << std::format("solve_seconds: {:.3f}\n", result->solve_seconds);
  return result->status == "optimal" ? exit_code::success
                                     : exit_code::non_optimal;
}

int print_naming_dialects(std::string_view filter,
                          std::ostream& out,
                          std::ostream& err)
{
  // Diagnostic dump of the naming + unit dictionaries.  Format is one
  // row per (canonical, dialect, alias, unit) tuple, tab-separated for
  // grep/awk friendliness.  The optional filter restricts the output to
  // a single dialect — useful when migrating from one tool to another.
  //
  // Class context is NOT printed: the global-alias index inside
  // NamesRegistry loses the per-alias class after build, and the
  // class-agnostic unit lookup is enough for the diagnostic use-case
  // (which is "what does PLEXOS call my pmax field?").
  const auto& names = NamesRegistry::instance();
  const auto& units = UnitRegistry::instance();

  // Single forward sweep through the per-alias index also gives us the
  // set of registered dialect names — used for an unknown-filter error
  // so `--list-dialects mistype` does not print zero rows silently.
  std::set<std::string, std::less<>> known_dialects;
  for (const auto& [canonical, aliases] : names.canonical_to_aliases()) {
    for (const auto& alias : aliases) {
      if (const auto d = names.dialect_for(alias); d.has_value()) {
        known_dialects.emplace(*d);
      }
    }
  }
  if (!filter.empty() && !known_dialects.contains(filter)) {
    err << std::format(
        "ERROR: --list-dialects: unknown dialect '{}'.  Known "
        "dialects: ",
        filter);
    bool first = true;
    for (const auto& d : known_dialects) {
      err << (first ? "" : ", ") << d;
      first = false;
    }
    err << '\n';
    return 1;
  }

  out << "# canonical\tdialect\talias\tunit\n";
  std::size_t printed = 0;
  for (const auto& [canonical, aliases] : names.canonical_to_aliases()) {
    for (const auto& alias : aliases) {
      const auto dialect = names.dialect_for(alias).value_or("");
      if (!filter.empty() && dialect != filter) {
        continue;
      }
      const auto unit =
          units.class_agnostic_unit_for(canonical, dialect).value_or("");
      out << std::format("{}\t{}\t{}\t{}\n", canonical, dialect, alias, unit);
      ++printed;
    }
  }
  if (filter.empty()) {
    out << std::format(
        "\n# {} rows ({} canonicals, {} dialects, names from {}, "
        "units from {})\n",
        printed,
        names.canonical_to_aliases().size(),
        known_dialects.size(),
        names.source_path().has_value() ? names.source_path()->string()
                                        : std::string("<built-in>"),
        units.source_path().has_value() ? units.source_path()->string()
                                        : std::string("<built-in>"));
  } else {
    out << std::format("\n# {} rows matching dialect '{}'\n", printed, filter);
  }
  return 0;
}

int dump_case(const std::vector<std::string>& files,
              std::ostream& out,
              std::ostream& err)
{
  if (files.empty()) {
    err << "ERROR: --dump-case needs the case files to merge\n";
    return exit_code::usage;
  }
  std::vector<std::filesystem::path> paths;
  paths.reserve(files.size());
  for (const auto& f : files) {
    paths.emplace_back(f);
  }
  const auto merged = merge_case_files(paths);
  if (!merged) {
    err << "ERROR: --dump-case: " << merged.error() << '\n';
    return exit_code::input_error;
  }
  out << merged->report_json() << '\n';
  return merged->ok() ? exit_code::success : exit_code::input_error;
}

int print_json_schema(std::string_view name, std::ostream& out)
{
  // An empty name dumps the full Planning schema; a name selects a known
  // top-level type; an unknown name is reported on stderr (by
  // dump_json_schema, which then returns an empty string).
  const auto schema = dump_json_schema(name);
  if (schema.empty()) {
    return 1;
  }
  out << schema << '\n';
  return 0;
}

namespace
{

/// Install the path sandbox of `--sandbox-root` / `$GTOPT_SANDBOX_ROOT`
/// (with `--sandbox-read-root`, `--sandbox-no-symlinks`).  Returns the
/// exit code on a usage error, nullopt when installed or not requested.
/// Called before the first case file is read: by the run, and by the
/// one-shot commands that read case files (`--solve-mps`, `--dump-case`;
/// #1214 H9: they used to run before the sandbox existed).
[[nodiscard]] std::optional<int> install_cli_sandbox(
    const cli::variables_map& vm, std::ostream& err)
{
  auto sandbox_cfg = path_sandbox_config_from_env();
  if (const auto root = get_opt<std::string>(vm, "sandbox-root")) {
    if (!sandbox_cfg) {
      sandbox_cfg = PathSandboxConfig {};
    }
    sandbox_cfg->root = *root;
  }
  if (sandbox_cfg) {
    if (vm.contains("sandbox-read-root")) {
      for (const auto& rr :
           vm["sandbox-read-root"].as<std::vector<std::string>>())
      {
        sandbox_cfg->read_roots.emplace_back(rr);
      }
    }
    if (vm.contains("sandbox-no-symlinks")) {
      sandbox_cfg->no_symlinks = true;
    }
    if (auto ok = install_path_sandbox(*sandbox_cfg); !ok) {
      err << "ERROR: " << ok.error() << '\n';
      return exit_code::usage;
    }
  } else if (vm.contains("sandbox-read-root")
             || vm.contains("sandbox-no-symlinks"))
  {
    err << "ERROR: --sandbox-read-root / --sandbox-no-symlinks need "
           "--sandbox-root (or $GTOPT_SANDBOX_ROOT)\n";
    return exit_code::usage;
  }
  return std::nullopt;
}

/// Apply the spdlog level/pattern implied by the CLI flags.
void configure_cli_logging(const cli::variables_map& vm,
                           const std::vector<std::string>& args,
                           bool quiet)
{
  spdlog::cfg::load_env_levels();

  // `--redact-paths`: every formatter built below (and the gtopt_N.log /
  // trace sinks added later) rewrites absolute paths.
  set_log_path_redaction(get_opt<bool>(vm, "redact-paths").value_or(false));

  // Use a clean pattern without source file/line information.
  spdlog::set_formatter(make_log_formatter("[%H:%M:%S.%e] %v"));

  // Default: info.  --verbose: trace.  --quiet: off.
  if (quiet) {
    spdlog::set_level(spdlog::level::off);
  } else if (vm.contains("verbose")) {
    spdlog::set_level(spdlog::level::trace);
  } else {
    spdlog::set_level(spdlog::level::info);
  }

  // `SPDLOG_LEVEL=...` command-line tokens (spdlog's argv convention).
  std::vector<const char*> argv;
  argv.reserve(args.size() + 1);
  argv.push_back("gtopt");
  for (const auto& a : args) {
    argv.push_back(a.c_str());
  }
  spdlog::cfg::load_argv_levels(static_cast<int>(argv.size()), argv.data());
}

/// One line describing the defaults file (for `--version`).
[[nodiscard]] std::string describe_defaults_file()
{
  const auto& d = try_builtin_defaults();
  if (!d) {
    return std::format("defaults file: ERROR: {}", d.error());
  }
  return std::format("defaults file: {} (schema {}, sha256 {}, {})",
                     d->path().string(),
                     d->schema_version(),
                     d->sha256(),
                     d->hash_verified() ? "verified" : "NOT verified");
}

/// `--show-defaults`: the loaded defaults file and every value.
int print_builtin_defaults(std::ostream& out, std::ostream& err)
{
  const auto& d = try_builtin_defaults();
  if (!d) {
    err << "ERROR: " << d.error() << '\n';
    return 2;
  }
  out << "# file:           " << d->path().string() << '\n'
      << "# source:         " << defaults_source_name(d->source()) << '\n'
      << "# sha256:         " << d->sha256() << '\n'
      << "# hash verified:  " << (d->hash_verified() ? "yes" : "no") << '\n'
      << "# schema version: " << d->schema_version() << '\n';
  std::string_view section;
  for (std::size_t i = 0; i < d->size(); ++i) {
    const auto& spec = d->specs()[i];
    if (spec.section != section) {
      section = spec.section;
      out << "\n[" << section << "]\n";
    }
    out << "# " << spec.doc;
    if (!spec.unit.empty()) {
      out << " [" << spec.unit << ']';
    }
    out << " (" << default_type_name(spec.type) << ")\n"
        << spec.key << " = " << d->text(i) << '\n';
  }
  return 0;
}

/// `--options-registry-json`: the option registry (#1103) as JSON.
int print_option_registry(std::ostream& out, std::ostream& err)
{
  const auto& d = try_builtin_defaults();
  if (!d) {
    err << "ERROR: " << d.error() << '\n';
    return 2;
  }
  out << option_registry_to_json(make_option_registry(*d)) << '\n';
  return 0;
}

/// Parse, merge config defaults, set up logging and run gtopt_main().
[[nodiscard]] int run_cli(const std::vector<std::string>& args,
                          std::ostream& out,
                          std::ostream& err,
                          bool stdout_is_tty)
{
  const auto desc = make_options_description();

  cli::positional_options_description pos_desc;
  pos_desc.add("system-file", -1);

  cli::variables_map vm;
  try {
    const auto parser =
        cli::command_line_parser(args).options(desc).positional(pos_desc);
    cli::store(parser, vm);
    cli::notify(vm);
    check_cli_string_numbers(vm);
  } catch (cli::parse_error& e) {
    out << "ERROR: " << e.what() << "\n";
    out << desc << "\n";
    return exit_code::usage;
  }

  if (vm.contains("verbose")) {
    spdlog::set_level(spdlog::level::trace);
  }

  if (vm.contains("help")) {
    print_cli_help(out, desc);
    return 0;
  }

  // Before anything can load a plugin (--solvers, --check-solvers, a run).
  if (vm.contains("plugin-check")) {
    const auto text = get_opt<std::string>(vm, "plugin-check").value_or("");
    const auto mode = parse_plugin_check_mode(text);
    if (!mode) {
      err << "ERROR: --plugin-check must be 'warning' or 'error', got '" << text
          << "'\n";
      return exit_code::usage;
    }
    SolverRegistry::set_plugin_check_mode(mode);
  }

  if (vm.contains("security-checks")) {
    const auto text = get_opt<std::string>(vm, "security-checks").value_or("");
    const auto mode = parse_security_checks_mode(text);
    if (!mode) {
      err << "ERROR: --security-checks must be 'auto', 'full' or 'light', got '"
          << text << "'\n";
      return exit_code::usage;
    }
    set_security_checks_cli(mode);
  }

  // Plugin trust / allow-lists travel as environment variables: the
  // registry and the solver plugins (which parse the parameter files) read
  // them.  Set here, before any thread or plugin exists.
  if (vm.contains("plugin-trust")) {
    const auto text = get_opt<std::string>(vm, "plugin-trust").value_or("");
    const auto mode = parse_plugin_trust_mode(text);
    if (!mode) {
      err << "ERROR: --plugin-trust must be 'standard' or 'strict', got '"
          << text << "'\n";
      return exit_code::usage;
    }
    platform::set_env(std::string {k_plugin_trust_env},
                      std::string {to_string(*mode)});
  }
  // Closed by default (closed_runtime.hpp): the opt-ins travel as
  // environment variables, read by the plugin registries.
  if (vm.contains("allow-external-plugins")) {
    platform::set_env(std::string {k_allow_external_plugins_env}, "1");
  }
  if (vm.contains("strict-loader")) {
    platform::set_env(std::string {k_strict_loader_env}, "1");
  }
  switch (const auto loader = running_loader_env_verdict(); loader.level) {
    case LoaderEnvVerdict::Level::none:
      break;
    case LoaderEnvVerdict::Level::debug:
      SPDLOG_DEBUG("{}", loader.message);
      break;
    case LoaderEnvVerdict::Level::warn:
      err << "gtopt: WARNING: " << loader.message << '\n';
      break;
    case LoaderEnvVerdict::Level::error:
      err << "ERROR: " << loader.message << '\n';
      return 2;
  }
  // --verify-binary travels as GTOPT_VERIFY_BINARY (gtopt_main reads it).
  if (vm.contains("verify-binary")) {
    platform::set_env(std::string {install_manifest::verify_env}, "1");
  }
  // --json-lenient travels as GTOPT_JSON_LENIENT, read by every JSON
  // parse site (planning files, --set overlays, user-constraint files).
  if (get_opt<bool>(vm, "json-lenient").value_or(false)) {
    platform::set_env(std::string {k_json_lenient_env}, "1");
  }
  for (const auto& [flag, env] :
       {
           std::pair {"plugin-allowlist", k_plugin_allowlist_env},
           std::pair {"solver-param-allowlist", k_solver_param_allowlist_env},
       })
  {
    if (const auto file = get_opt<std::string>(vm, flag)) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(*file, ec)) {
        err << std::format(
            "ERROR: --{} file '{}' does not exist\n", flag, *file);
        return exit_code::usage;
      }
      const auto abs = std::filesystem::absolute(*file, ec);
      platform::set_env(std::string {env}, ec ? *file : abs.string());
    }
  }

  if (vm.contains("version")) {
    // First line: the bare version (scripts read it with `head -1`).
    const auto [mode, source] = SolverRegistry::effective_plugin_check();
    out << build_info().version_string() << '\n'
        << describe_plugin_check(mode, source) << '\n'
        << effective_security_checks().describe() << '\n'
        << describe_kappa_mode() << '\n'
        << describe_defaults_file() << '\n';
    // The solver libraries this gtopt runs with (HiGHS: fork, githash,
    // HiPO; #1120).  After the fixed lines: `head -1` and the
    // lines above stay where scripts read them.
    // Cheap and side-effect free: only the open-source plugins are
    // opened, without the validation probe; no backend, solver
    // environment or licence check (commercial plugins: --solvers).
    auto& registry = SolverRegistry::instance();
    {
      // Plugin-load diagnostics are not part of the `--version` answer:
      // stdout carries only the lines above and the library block.  The
      // INFO lines of the load are dropped (`--verbose` keeps them) and
      // a warning or error (a refused plugin) goes to stderr.
      const VersionLogScope log_scope {vm.contains("verbose")};
      registry.load_plugins_unprobed(k_version_solver_plugins);
    }
    out << describe_solver_libraries(registry);
    return 0;
  }

  if (vm.contains("show-defaults")) {
    return print_builtin_defaults(out, err);
  }

  if (vm.contains("options-registry-json")) {
    return print_option_registry(out, err);
  }

  if (vm.contains("solvers")) {
    return print_available_solvers(out);
  }

  if (vm.contains("list-linear-solvers")) {
    return print_linear_solvers(out);
  }

  if (vm.contains("check-solvers")) {
    return run_check_solvers_command(
        get_opt<std::string>(vm, "check-solvers").value_or(""),
        vm.contains("verbose"),
        out,
        err);
  }

  if (vm.contains("solve-mps")) {
    if (const auto rc = install_cli_sandbox(vm, err)) {
      return *rc;
    }
    SolverOptions mps_opts;
    try {
      if (const auto algo = get_opt<std::string>(vm, "algorithm")) {
        mps_opts.algorithm = parse_lp_algorithm(*algo);
      }
    } catch (const std::exception& e) {
      err << "ERROR: " << e.what() << '\n';
      return exit_code::usage;
    }
    mps_opts.threads = get_opt<int>(vm, "threads").value_or(0);
    mps_opts.mip_gap = get_opt<double>(vm, "mip-gap");
    mps_opts.time_limit = get_opt<double>(vm, "time-limit");
    return run_solve_mps_command(
        get_opt<std::string>(vm, "solve-mps").value_or(""),
        get_opt<std::string>(vm, "solver").value_or(""),
        mps_opts,
        out,
        err);
  }

  if (vm.contains("list-dialects")) {
    return print_naming_dialects(
        get_opt<std::string>(vm, "list-dialects").value_or(""), out, err);
  }

  if (vm.contains("json-schema")) {
    return print_json_schema(
        get_opt<std::string>(vm, "json-schema").value_or(""), out);
  }

  if (vm.contains("dump-case")) {
    if (const auto rc = install_cli_sandbox(vm, err)) {
      return *rc;
    }
    std::vector<std::string> files;
    if (vm.contains("system-file")) {
      files = vm["system-file"].as<std::vector<std::string>>();
    }
    return dump_case(files, out, err);
  }

  // The built-in option defaults: load and validate the
  // installed defaults file before any option is resolved, so a missing
  // or invalid file ends the run here with a clear message (exit 2,
  // input error) instead of at the first default used.
  if (const auto& defaults = try_builtin_defaults(); !defaults) {
    err << "ERROR: " << defaults.error() << '\n';
    return 2;
  }

  // --solver validation is handled lazily: SolverRegistry::create()
  // will attempt to load only the requested plugin on demand.  If the
  // solver is unavailable, create() throws a clear error listing all
  // available solvers (after loading all pending plugins).

  std::vector<std::string> system_files;
  if (vm.contains("system-file")) {
    system_files = vm["system-file"].as<std::vector<std::string>>();
  }
  // When no files are given, gtopt_main() will try to auto-detect a
  // planning JSON in the current directory (convention:
  // dirname/dirname.json).

  // Build MainOptions from CLI, then attach the config-file defaults.  We
  // need these *before* setting up logging so the file-sink redirect
  // (when stdout is not a TTY) knows where the resolved output/log
  // directory lives.
  auto main_opts = parse_main_options(vm, std::move(system_files));
  // Config file: an explicit `--config FILE` (must exist), otherwise
  // $GTOPT_CONFIG / ~/.gtopt.conf.  The current directory is never
  // searched implicitly (see find_config_file).
  std::filesystem::path config_path;
  if (const auto explicit_config = get_opt<std::string>(vm, "config")) {
    config_path = *explicit_config;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(config_path, ec)) {
      err << std::format("ERROR: --config file '{}' does not exist\n",
                         config_path.string());
      return exit_code::usage;
    }
  } else {
    config_path = find_config_file();
  }
  // Config-file values sit BELOW the planning JSON and `--set` (see
  // MainOptions::config_defaults); only runtime-only keys are merged here.
  split_config_defaults(main_opts, load_gtopt_config_from(config_path));

  // Path sandbox: before any case file is opened, log files included.
  if (const auto rc = install_cli_sandbox(vm, err)) {
    return *rc;
  }

  const auto quiet = get_opt<bool>(vm, "quiet").value_or(false);
  configure_cli_logging(vm, args, quiet);

  // Non-interactive stdout (run via run_gtopt, CI, redirection, …):
  // suppress every spdlog message on stdout and route them only to
  // <log_directory>/gtopt_N.log (default <output_directory>/logs, see
  // gtopt::resolve_log_directory).  The calling process gets a clean
  // stdout and a single canonical log file — no duplicate tee-ing
  // required on the Python side.
  //
  // We pre-resolve directory arguments here so the log file lands next
  // to the rest of the output (e.g. case_dir/results/logs/...);
  // gtopt_main() repeats resolve_planning_args() and is idempotent.
  // The logger policy (`--log-async-policy`, `--no-async-logger`,
  // `--trace-log`) is selected before the log file sink is built, so
  // gtopt_N.log gets it from its first line.  An unknown policy name is
  // reported by gtopt_main.
  if (const auto policy = resolve_log_async_policy(main_opts); policy) {
    set_log_async_policy(*policy);
  }

  if (!quiet && !stdout_is_tty) {
    if (auto resolved = resolve_planning_args(main_opts); resolved) {
      main_opts = std::move(*resolved);
    }
    setup_file_logging(main_opts, /*suppress_stdout=*/true);
  }

  SPDLOG_INFO("starting gtopt {}", build_info().version_string());
  if (config_path.empty()) {
    SPDLOG_INFO("config file: none loaded");
  } else {
    std::error_code ec;
    const auto shown = std::filesystem::absolute(config_path, ec);
    SPDLOG_INFO("config file: {}", (ec ? config_path : shown).string());
  }
  if (const auto sb = active_path_sandbox(); sb != nullptr) {
    SPDLOG_INFO("{}", sb->describe());
  }
  if (has_ignored_cwd_config(config_path)) {
    SPDLOG_WARN(
        "ignoring ./.gtopt.conf in the current directory: it is no longer "
        "read implicitly; pass --config ./.gtopt.conf (or set "
        "$GTOPT_CONFIG) to use it");
  }

  // The run manifest (when the planning turns it on) records argv and
  // the config file of this invocation.
  RunManifest::instance().stage_cli(args, config_path);

  auto result = gtopt_main(main_opts);
  std::ignore = report_log_health();
  if (result.has_value()) {
    flush_default_logger_best_effort();
    return *result;  // 0 = optimal, 1 = non-optimal
  }
  SPDLOG_CRITICAL(result.error());
  const int exit_code = classify_error_exit_code(result.error());
  flush_default_logger_best_effort();
  return exit_code;
}

}  // namespace

int gtopt_cli_main(const std::vector<std::string>& args,
                   std::ostream& out,
                   std::ostream& err,
                   bool stdout_is_tty)
{
  try {
    return run_cli(args, out, err, stdout_is_tty);
  } catch (const std::exception& ex) {
    try {
      SPDLOG_CRITICAL("Exception: {}", ex.what());
    } catch (...) {
      SPDLOG_CRITICAL(ex.what());
    }
    flush_default_logger_best_effort();
    return 3;  // internal error
  } catch (...) {
    SPDLOG_CRITICAL("Unknown exception");
    flush_default_logger_best_effort();
    return 3;  // internal error
  }
}

}  // namespace gtopt
