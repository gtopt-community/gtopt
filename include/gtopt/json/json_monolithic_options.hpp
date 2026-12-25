/**
 * @file      json_monolithic_options.hpp
 * @brief     JSON serialization for MonolithicOptions
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_enum_option.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/monolithic_options.hpp>

namespace daw::json
{
using gtopt::BoundaryCutSharingMode;
using gtopt::BoundaryCutsMode;
using gtopt::MipStartDive;
using gtopt::MipStartDomainRules;
using gtopt::MipStartEffort;
using gtopt::MipStartInject;
using gtopt::MipStartOptions;
using gtopt::MipStartPeakInjection;
using gtopt::MipStartRelax;
using gtopt::MipStartRound;
using gtopt::MipStartScipRepair;
using gtopt::MipStartSkipProven;
using gtopt::MipStartUnservedGuard;
using gtopt::MipStartWindow;
using gtopt::MipUnservedCheck;
using gtopt::MonolithicOptions;
using gtopt::RelaxInfeasibleAction;
using gtopt::SolveMode;
using gtopt::SolverOptions;

// ── MipStartWindow ──────────────────────────────────────────────────────────

struct MipStartWindowConstructor
{
  [[nodiscard]] MipStartWindow operator()(OptReal start, OptReal end) const
  {
    return MipStartWindow {.start = start, .end = end};
  }
};

template<>
struct json_data_contract<MipStartWindow>
{
  using constructor_t = MipStartWindowConstructor;

  using type = json_member_list<json_number_null<"start", OptReal>,
                                json_number_null<"end", OptReal>>;

  static auto to_json_data(MipStartWindow const& opt)
  {
    return gtopt::json_tuple(opt.start, opt.end);
  }
};

// ── MipStartPeakInjection ───────────────────────────────────────────────────

struct MipStartPeakInjectionConstructor
{
  [[nodiscard]] MipStartPeakInjection operator()(
      OptBool enabled,
      std::optional<MipStartWindow> peak_window,
      std::optional<MipStartWindow> solar_window) const
  {
    return MipStartPeakInjection {
        .enabled = enabled,
        .peak_window = peak_window.value_or(MipStartWindow {}),
        .solar_window = solar_window.value_or(MipStartWindow {}),
    };
  }
};

template<>
struct json_data_contract<MipStartPeakInjection>
{
  using constructor_t = MipStartPeakInjectionConstructor;

  using type =
      json_member_list<json_bool_null<"enabled", OptBool>,
                       json_class_null<"peak_window", MipStartWindow>,
                       json_class_null<"solar_window", MipStartWindow>>;

  static auto to_json_data(MipStartPeakInjection const& opt)
  {
    return gtopt::json_tuple(opt.enabled,
                             std::optional<MipStartWindow> {opt.peak_window},
                             std::optional<MipStartWindow> {opt.solar_window});
  }
};

// ── MipStartDomainRules ─────────────────────────────────────────────────────

struct MipStartDomainRulesConstructor
{
  [[nodiscard]] MipStartDomainRules operator()(
      OptBool min_up_down,
      OptBool commitment_logic,
      std::optional<MipStartPeakInjection> peak_injection) const
  {
    return MipStartDomainRules {
        .min_up_down = min_up_down,
        .commitment_logic = commitment_logic,
        .peak_injection = peak_injection.value_or(MipStartPeakInjection {}),
    };
  }
};

template<>
struct json_data_contract<MipStartDomainRules>
{
  using constructor_t = MipStartDomainRulesConstructor;

  using type = json_member_list<
      json_bool_null<"min_up_down", OptBool>,
      json_bool_null<"commitment_logic", OptBool>,
      json_class_null<"peak_injection", MipStartPeakInjection>>;

  static auto to_json_data(MipStartDomainRules const& opt)
  {
    return gtopt::json_tuple(
        opt.min_up_down,
        opt.commitment_logic,
        std::optional<MipStartPeakInjection> {opt.peak_injection});
  }
};

// ── MipStartRelax ───────────────────────────────────────────────────────────

struct MipStartRelaxConstructor
{
  [[nodiscard]] MipStartRelax operator()(
      std::optional<SolverOptions> solver_options,
      OptBool check,
      OptBool report_saturated,
      OptName on_infeasible_str) const
  {
    MipStartRelax opts;
    opts.solver_options = std::move(solver_options);
    opts.check = check;
    opts.report_saturated = report_saturated;
    if (on_infeasible_str) {
      opts.on_infeasible = gtopt::require_enum<RelaxInfeasibleAction>(
          "on_infeasible", *on_infeasible_str);
    }
    return opts;
  }
};

template<>
struct json_data_contract<MipStartRelax>
{
  using constructor_t = MipStartRelaxConstructor;

  using type =
      // A per-pass block: overlaid on the solve's options in
      // apply_mip_start, so an omitted field must keep its sentinel (the
      // top-level defaults, threads = 2 / barrier / scaling, would override
      // the user's solver_options, e.g. threads = 8 -> 2).
      json_member_list<json_pass_solver_options_null<"solver_options">,
                       json_bool_null<"check", OptBool>,
                       json_bool_null<"report_saturated", OptBool>,
                       json_string_null<"on_infeasible", OptName>>;

  static auto to_json_data(MipStartRelax const& opt)
  {
    return gtopt::json_tuple(opt.solver_options,
                             opt.check,
                             opt.report_saturated,
                             detail::enum_to_opt_name(opt.on_infeasible));
  }
};

// ── MipStartRound ───────────────────────────────────────────────────────────

struct MipStartRoundConstructor
{
  [[nodiscard]] MipStartRound operator()(OptReal threshold) const
  {
    return MipStartRound {.threshold = threshold};
  }
};

template<>
struct json_data_contract<MipStartRound>
{
  using constructor_t = MipStartRoundConstructor;

  using type = json_member_list<json_number_null<"threshold", OptReal>>;

  static auto to_json_data(MipStartRound const& opt)
  {
    return gtopt::json_tuple(opt.threshold);
  }
};

// ── MipStartDive ────────────────────────────────────────────────────────────

struct MipStartDiveConstructor
{
  [[nodiscard]] MipStartDive operator()(OptBool enabled,
                                        OptBool propagate,
                                        OptBool verify,
                                        OptInt repair_rounds,
                                        OptBool sub_mip,
                                        OptReal sub_mip_time_limit,
                                        OptReal penalty,
                                        OptName elastic_algorithm_str,
                                        OptBool verify_crossover,
                                        OptBool elastic_crossover,
                                        OptBool polish_vertex,
                                        OptName polish_algorithm_str,
                                        OptReal elastic_time_limit,
                                        OptBool verify_unclear_retry,
                                        OptBool repair_by_unit,
                                        OptReal verify_accept_tol,
                                        OptReal repair_move_tol) const
  {
    MipStartDive opts {
        .enabled = enabled,
        .propagate = propagate,
        .verify = verify,
        .repair_rounds = repair_rounds,
        .sub_mip = sub_mip,
        .sub_mip_time_limit = sub_mip_time_limit,
        .penalty = penalty,
        .verify_crossover = verify_crossover,
        .verify_unclear_retry = verify_unclear_retry,
        .verify_accept_tol = verify_accept_tol,
        .elastic_crossover = elastic_crossover,
        .polish_vertex = polish_vertex,
        .elastic_time_limit = elastic_time_limit,
        .repair_by_unit = repair_by_unit,
        .repair_move_tol = repair_move_tol,
    };
    if (elastic_algorithm_str) {
      opts.elastic_algorithm = gtopt::require_enum<LPAlgo>(
          "elastic_algorithm", *elastic_algorithm_str);
    }
    if (polish_algorithm_str) {
      opts.polish_algorithm = gtopt::require_enum<LPAlgo>(
          "polish_algorithm", *polish_algorithm_str);
    }
    return opts;
  }
};

template<>
struct json_data_contract<MipStartDive>
{
  using constructor_t = MipStartDiveConstructor;

  using type = json_member_list<json_bool_null<"enabled", OptBool>,
                                json_bool_null<"propagate", OptBool>,
                                json_bool_null<"verify", OptBool>,
                                json_number_null<"repair_rounds", OptInt>,
                                json_bool_null<"sub_mip", OptBool>,
                                json_number_null<"sub_mip_time_limit", OptReal>,
                                json_number_null<"penalty", OptReal>,
                                json_string_null<"elastic_algorithm", OptName>,
                                json_bool_null<"verify_crossover", OptBool>,
                                json_bool_null<"elastic_crossover", OptBool>,
                                json_bool_null<"polish_vertex", OptBool>,
                                json_string_null<"polish_algorithm", OptName>,
                                json_number_null<"elastic_time_limit", OptReal>,
                                json_bool_null<"verify_unclear_retry", OptBool>,
                                json_bool_null<"repair_by_unit", OptBool>,
                                json_number_null<"verify_accept_tol", OptReal>,
                                json_number_null<"repair_move_tol", OptReal>>;

  static auto to_json_data(MipStartDive const& opt)
  {
    return gtopt::json_tuple(opt.enabled,
                             opt.propagate,
                             opt.verify,
                             opt.repair_rounds,
                             opt.sub_mip,
                             opt.sub_mip_time_limit,
                             opt.penalty,
                             detail::enum_to_opt_name(opt.elastic_algorithm),
                             opt.verify_crossover,
                             opt.elastic_crossover,
                             opt.polish_vertex,
                             detail::enum_to_opt_name(opt.polish_algorithm),
                             opt.elastic_time_limit,
                             opt.verify_unclear_retry,
                             opt.repair_by_unit,
                             opt.verify_accept_tol,
                             opt.repair_move_tol);
  }
};

// ── MipStartScipRepair ──────────────────────────────────────────────────────

struct MipStartScipRepairConstructor
{
  [[nodiscard]] MipStartScipRepair operator()(OptBool enabled) const
  {
    return MipStartScipRepair {.enabled = enabled};
  }
};

template<>
struct json_data_contract<MipStartScipRepair>
{
  using constructor_t = MipStartScipRepairConstructor;

  using type = json_member_list<json_bool_null<"enabled", OptBool>>;

  static auto to_json_data(MipStartScipRepair const& opt)
  {
    return gtopt::json_tuple(opt.enabled);
  }
};

// ── MipStartUnservedGuard ───────────────────────────────────────────────────

template<>
struct json_data_contract<MipStartUnservedGuard>
{
  using type = json_member_list<json_bool_null<"enabled", OptBool>,
                                json_bool_null<"drop_on_fail", OptBool>,
                                json_number_null<"tolerance", OptReal>,
                                json_number_null<"repair_rounds", OptInt>,
                                json_bool_null<"rerun_unguarded", OptBool>>;

  static auto to_json_data(MipStartUnservedGuard const& opt)
  {
    return gtopt::json_tuple(opt.enabled,
                             opt.drop_on_fail,
                             opt.tolerance,
                             opt.repair_rounds,
                             opt.rerun_unguarded);
  }
};

// ── MipUnservedCheck ────────────────────────────────────────────────────────

template<>
struct json_data_contract<MipUnservedCheck>
{
  using type = json_member_list<json_bool_null<"enabled", OptBool>,
                                json_bool_null<"tighten", OptBool>,
                                json_number_null<"max_rounds", OptInt>,
                                json_number_null<"gap_fraction", OptReal>,
                                json_number_null<"min_gap", OptReal>,
                                json_number_null<"min_unserved", OptReal>,
                                json_number_null<"tolerance", OptReal>>;

  static auto to_json_data(MipUnservedCheck const& opt)
  {
    return gtopt::json_tuple(opt.enabled,
                             opt.tighten,
                             opt.max_rounds,
                             opt.gap_fraction,
                             opt.min_gap,
                             opt.min_unserved,
                             opt.tolerance);
  }
};

// ── MipStartInject ──────────────────────────────────────────────────────────

struct MipStartInjectConstructor
{
  [[nodiscard]] MipStartInject operator()(OptName effort_str,
                                          OptBool root_basis) const
  {
    MipStartInject opts;
    if (effort_str) {
      opts.effort = gtopt::require_enum<MipStartEffort>("effort", *effort_str);
    }
    opts.root_basis = root_basis;
    return opts;
  }
};

template<>
struct json_data_contract<MipStartInject>
{
  using constructor_t = MipStartInjectConstructor;

  using type = json_member_list<json_string_null<"effort", OptName>,
                                json_bool_null<"root_basis", OptBool>>;

  static auto to_json_data(MipStartInject const& opt)
  {
    return gtopt::json_tuple(detail::enum_to_opt_name(opt.effort),
                             opt.root_basis);
  }
};

// ── MipStartSkipProven ──────────────────────────────────────────────────────

template<>
struct json_data_contract<MipStartSkipProven>
{
  using type = json_member_list<json_bool_null<"enabled", OptBool>,
                                json_number_null<"gap_factor", OptReal>>;

  static auto to_json_data(MipStartSkipProven const& opt)
  {
    return gtopt::json_tuple(opt.enabled, opt.gap_factor);
  }
};

// ── MipStartOptions ─────────────────────────────────────────────────────────

struct MipStartOptionsConstructor
{
  [[nodiscard]] MipStartOptions operator()(
      OptBool enabled,
      std::optional<MipStartRelax> relax,
      std::optional<MipStartRound> round,
      std::optional<MipStartDomainRules> domain_rules,
      std::optional<MipStartDive> dive,
      std::optional<MipStartScipRepair> scip_repair,
      std::optional<MipStartUnservedGuard> unserved_guard,
      std::optional<MipUnservedCheck> unserved_check,
      std::optional<MipStartInject> inject,
      OptName from_file,
      OptName dump_file,
      OptName seed_solution_file,
      OptBool skip_relaxation,
      OptName root_basis_cache_file,
      OptBool root_basis_cache_refresh,
      OptName root_basis_cache_algorithm,
      std::optional<MipStartSkipProven> skip_proven,
      OptBool reuse_verify_basis,
      OptBool reuse_verify_solution) const
  {
    return MipStartOptions {
        .enabled = enabled,
        .relax = relax.value_or(MipStartRelax {}),
        .round = round.value_or(MipStartRound {}),
        .domain_rules = domain_rules.value_or(MipStartDomainRules {}),
        .dive = dive.value_or(MipStartDive {}),
        .scip_repair = scip_repair.value_or(MipStartScipRepair {}),
        .unserved_guard = unserved_guard.value_or(MipStartUnservedGuard {}),
        .unserved_check = unserved_check.value_or(MipUnservedCheck {}),
        .inject = inject.value_or(MipStartInject {}),
        .from_file = std::move(from_file),
        .dump_file = std::move(dump_file),
        .seed_solution_file = std::move(seed_solution_file),
        .skip_relaxation = skip_relaxation,
        .root_basis_cache_file = std::move(root_basis_cache_file),
        .root_basis_cache_refresh = root_basis_cache_refresh,
        .root_basis_cache_algorithm = std::move(root_basis_cache_algorithm),
        .skip_proven = skip_proven.value_or(MipStartSkipProven {}),
        .reuse_verify_basis = reuse_verify_basis,
        .reuse_verify_solution = reuse_verify_solution,
    };
  }
};

template<>
struct json_data_contract<MipStartOptions>
{
  using constructor_t = MipStartOptionsConstructor;

  using type =
      json_member_list<json_bool_null<"enabled", OptBool>,
                       json_class_null<"relax", MipStartRelax>,
                       json_class_null<"round", MipStartRound>,
                       json_class_null<"domain_rules", MipStartDomainRules>,
                       json_class_null<"dive", MipStartDive>,
                       json_class_null<"scip_repair", MipStartScipRepair>,
                       json_class_null<"unserved_guard", MipStartUnservedGuard>,
                       json_class_null<"unserved_check", MipUnservedCheck>,
                       json_class_null<"inject", MipStartInject>,
                       json_string_null<"from_file", OptName>,
                       json_string_null<"dump_file", OptName>,
                       json_string_null<"seed_solution_file", OptName>,
                       json_bool_null<"skip_relaxation", OptBool>,
                       json_string_null<"root_basis_cache_file", OptName>,
                       json_bool_null<"root_basis_cache_refresh", OptBool>,
                       json_string_null<"root_basis_cache_algorithm", OptName>,
                       json_class_null<"skip_proven", MipStartSkipProven>,
                       json_bool_null<"reuse_verify_basis", OptBool>,
                       json_bool_null<"reuse_verify_solution", OptBool>>;

  static auto to_json_data(MipStartOptions const& opt)
  {
    return gtopt::json_tuple(
        opt.enabled,
        std::optional<MipStartRelax> {opt.relax},
        std::optional<MipStartRound> {opt.round},
        std::optional<MipStartDomainRules> {opt.domain_rules},
        std::optional<MipStartDive> {opt.dive},
        std::optional<MipStartScipRepair> {opt.scip_repair},
        std::optional<MipStartUnservedGuard> {opt.unserved_guard},
        std::optional<MipUnservedCheck> {opt.unserved_check},
        std::optional<MipStartInject> {opt.inject},
        opt.from_file,
        opt.dump_file,
        opt.seed_solution_file,
        opt.skip_relaxation,
        opt.root_basis_cache_file,
        opt.root_basis_cache_refresh,
        opt.root_basis_cache_algorithm,
        std::optional<MipStartSkipProven> {opt.skip_proven},
        opt.reuse_verify_basis,
        opt.reuse_verify_solution);
  }
};

/// Custom constructor: converts JSON strings → typed enums
struct MonolithicOptionsConstructor
{
  [[nodiscard]] MonolithicOptions operator()(
      OptName solve_mode_str,
      OptName boundary_cuts_file,
      OptName boundary_cuts_mode_str,
      OptName boundary_cut_sharing_mode_str,
      OptInt boundary_max_iterations,
      std::optional<SolverOptions> solver_options,
      std::optional<MipStartOptions> mip_start) const
  {
    MonolithicOptions opts;
    if (solve_mode_str) {
      opts.solve_mode =
          gtopt::require_enum<SolveMode>("solve_mode", *solve_mode_str);
    }
    opts.boundary_cuts_file = std::move(boundary_cuts_file);
    if (boundary_cuts_mode_str) {
      opts.boundary_cuts_mode = gtopt::require_enum<BoundaryCutsMode>(
          "boundary_cuts_mode", *boundary_cuts_mode_str);
    }
    if (boundary_cut_sharing_mode_str) {
      opts.boundary_cut_sharing_mode =
          gtopt::require_enum<BoundaryCutSharingMode>(
              "boundary_cut_sharing_mode", *boundary_cut_sharing_mode_str);
    }
    opts.boundary_max_iterations = boundary_max_iterations;
    opts.solver_options = std::move(solver_options);
    opts.mip_start = std::move(mip_start);
    return opts;
  }
};

template<>
struct json_data_contract<MonolithicOptions>
{
  using constructor_t = MonolithicOptionsConstructor;

  using type =
      json_member_list<json_string_null<"solve_mode", OptName>,
                       json_string_null<"boundary_cuts_file", OptName>,
                       json_string_null<"boundary_cuts_mode", OptName>,
                       json_string_null<"boundary_cut_sharing_mode", OptName>,
                       json_number_null<"boundary_max_iterations", OptInt>,
                       json_pass_solver_options_null<"solver_options">,
                       json_class_null<"mip_start", MipStartOptions>>;

  static auto to_json_data(MonolithicOptions const& opt)
  {
    return gtopt::json_tuple(
        detail::enum_to_opt_name(opt.solve_mode),
        opt.boundary_cuts_file,
        detail::enum_to_opt_name(opt.boundary_cuts_mode),
        detail::enum_to_opt_name(opt.boundary_cut_sharing_mode),
        opt.boundary_max_iterations,
        opt.solver_options,
        opt.mip_start);
  }
};

}  // namespace daw::json
