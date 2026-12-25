/**
 * @file      gtopt_cli.hpp
 * @brief     Testable command-line front end of the gtopt standalone binary
 * @date      2026-11-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `standalone/source/main.cpp` is a thin wrapper around
 * `gtopt_cli_main()`.  Everything the binary does before handing a
 * `MainOptions` to `gtopt_main()` — argument parsing, the informational
 * sub-commands (`--help`, `--version`, `--solvers`, `--check-solvers`,
 * `--solve-mps`,
 * `--list-dialects`, `--json-schema`), config-file merging, logging set-up
 * and the exit-code mapping — lives here so unit tests can drive it with
 * an argument vector and capture the output streams instead of spawning
 * the process.
 *
 * Exit codes: the one table is `gtopt::ExitCode` (gtopt/exit_code.hpp,
 * docs/usage.md "Exit codes"): 0 success, 1 non-optimal or a failed info
 * command, 2 usage or input error, 3 internal error, 4 stopped on request
 * (outputs complete), 5 stopped with outputs incomplete, 6 forced exit,
 * 7 output failure (stdout closed early).
 */

#pragma once

#include <array>
#include <filesystem>
#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/cli_options.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// Print the `--help` text: the option table followed by the examples
/// and output-layout sections.
void print_cli_help(std::ostream& out, const cli::options_description& desc);

/// `--solvers`: list the loadable LP solver plugins (or the search
/// directories, load errors and hints when none is found).
/// @return 0, or 2 when a plugin check failed under `--plugin-trust
/// strict` (the listing is still printed, followed by the error).
[[nodiscard]] int print_available_solvers(std::ostream& out);

class SolverRegistry;

/// The plugins `--version` opens (`SolverRegistry::load_plugins_unprobed`:
/// no probe, no backend, no licence).  The commercial plugins (CPLEX,
/// Gurobi, MindOpt, cuOpt) and SCIP are never opened by `--version`:
/// opening them can initialise a vendor environment or a licence check.
inline constexpr std::array<std::string_view, 2> k_version_solver_plugins {
    "highs",
    "osi",
};

/// The "LP solver libraries:" block of `--version`: one line per solver
/// of the loaded plugins of `k_version_solver_plugins` with the library's
/// own description (`solver_library_summary`; HiGHS: fork, githash,
/// HiPO), or a "none loaded" line, then a hint to `gtopt --solvers`.
/// Does not load plugins itself.
[[nodiscard]] std::string describe_solver_libraries(
    const SolverRegistry& registry);

/// `--list-linear-solvers`: the sparse LU backends (available or not,
/// with version, licence and location / why missing).
/// @return 0.
[[nodiscard]] int print_linear_solvers(std::ostream& out);

/// `--check-solvers [NAME]`: run the solver self-test suite.  An empty
/// @p solver runs every available solver; an unknown one is reported on
/// @p err.
/// @return 0 when every test passes, 1 otherwise, 2 when a plugin check
/// failed under `--plugin-trust strict`.
[[nodiscard]] int run_check_solvers_command(std::string_view solver,
                                            bool verbose,
                                            std::ostream& out,
                                            std::ostream& err);

/// `--solve-mps FILE`: read an MPS file (`.mps`, `.mps.gz`, `.mps.zst`;
/// mps_reader.hpp), solve it once with the @p solver plugin (empty: the
/// priority default) and @p options, and print the problem size, solver,
/// status and objective (one `key: value` line each) on @p out.
/// @return 0 optimal, 1 not optimal, 2 unreadable / invalid file or
/// unknown solver, 8 the solver raised an error.
[[nodiscard]] int run_solve_mps_command(const std::filesystem::path& file,
                                        std::string_view solver,
                                        const SolverOptions& options,
                                        std::ostream& out,
                                        std::ostream& err);

/// `--list-dialects [NAME]`: tab-separated dump of the naming/unit
/// registries, optionally restricted to one dialect.
/// @return 0 on success, 1 for an unknown dialect filter.
[[nodiscard]] int print_naming_dialects(std::string_view filter,
                                        std::ostream& out,
                                        std::ostream& err);

/// `--json-schema [NAME]`: dump the JSON Schema of the input model.
/// @return 0 on success, 1 for an unknown schema name.
[[nodiscard]] int print_json_schema(std::string_view name, std::ostream& out);

/// `--dump-case`: merge @p files with the merge_by_uid rule
/// (merge_by_uid.hpp) and print `CaseMerger::report_json()` on @p out.
/// 0 when they merge, 2 (input error) on a conflict or an unreadable
/// file, usage error without files.
[[nodiscard]] int dump_case(const std::vector<std::string>& files,
                            std::ostream& out,
                            std::ostream& err);

/**
 * @brief Full command-line entry point of the gtopt binary.
 *
 * @param args            Command-line arguments WITHOUT the program name
 *                        (i.e. `argv[1..argc)`).
 * @param out             Stream for regular output (help, listings).
 * @param err             Stream for error diagnostics of the info commands.
 * @param stdout_is_tty   Whether the process stdout is interactive.  When
 *                        false (and not `--quiet`), spdlog output is
 *                        redirected to `<log_directory>/gtopt_N.log`.
 *                        `main()` passes `isatty(STDOUT_FILENO) != 0`.
 * @return Process exit code (see file header).
 */
[[nodiscard]] int gtopt_cli_main(const std::vector<std::string>& args,
                                 std::ostream& out,
                                 std::ostream& err,
                                 bool stdout_is_tty);

}  // namespace gtopt
