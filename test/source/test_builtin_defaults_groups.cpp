// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_builtin_defaults_groups.cpp
 * @brief     Defaults file: every option group, its values and its checks
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/ac_check.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_validation.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/validate_option_ranges.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

struct GroupDefault
{
  std::string_view section;
  std::string_view key;
  std::string_view text;
};

/// The defaults that were C++ literals before this file had them, with the
/// values they had there.  A change of a default changes this table too.
constexpr auto k_group_defaults = std::to_array<GroupDefault>({
    {
        .section = "planning",
        .key = "input-directory",
        .text = "input",
    },
    {
        .section = "planning",
        .key = "input-format",
        .text = "parquet",
    },
    {
        .section = "planning",
        .key = "lp-compression",
        .text = "zstd",
    },
    {
        .section = "planning",
        .key = "output-directory",
        .text = "output",
    },
    {
        .section = "planning",
        .key = "output-format",
        .text = "parquet",
    },
    {
        .section = "planning",
        .key = "output-compression",
        .text = "zstd",
    },
    {
        .section = "planning",
        .key = "output-compression-level",
        .text = "3",
    },
    {
        .section = "planning",
        .key = "use-uid-fname",
        .text = "true",
    },
    {
        .section = "planning",
        .key = "annual-discount-rate",
        .text = "0.0",
    },
    {
        .section = "planning",
        .key = "output-round-decimals",
        .text = "7",
    },
    {
        .section = "planning",
        .key = "output-drop-rounded-zeros",
        .text = "true",
    },
    {
        .section = "planning",
        .key = "output-write-empty",
        .text = "true",
    },
    {
        .section = "planning",
        .key = "output-mantissa-bits",
        .text = "24",
    },
    {
        .section = "planning",
        .key = "output-partition",
        .text = "per_scene",
    },
    {
        .section = "planning",
        .key = "output-buffer-cells",
        .text = "512",
    },
    {
        .section = "planning",
        .key = "output-row-group-rows",
        .text = "65536",
    },
    {
        .section = "planning",
        .key = "output-key-encoding",
        .text = "delta",
    },
    {
        .section = "planning",
        .key = "output-value-encoding",
        .text = "auto",
    },
    {
        .section = "planning",
        .key = "output-probe-overlap",
        .text = "true",
    },
    {
        .section = "planning",
        .key = "output-flush-parallel",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "output-fsync",
        .text = "critical",
    },
    {
        .section = "planning",
        .key = "output-preflight",
        .text = "true",
    },
    {
        .section = "planning",
        .key = "output-min-free-mb",
        .text = "1024",
    },
    {
        .section = "planning",
        .key = "keep-partial-outputs",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "output-anonymous-staging",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "output-usage-metrics",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "output-dense-integer",
        .text = "true",
    },
    {
        .section = "planning",
        .key = "output-dense-continuous",
        .text = "true",
    },
    {
        .section = "planning",
        .key = "signal-handling",
        .text = "graceful",
    },
    {
        .section = "planning",
        .key = "time-limits-count-suspended",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "method",
        .text = "monolithic",
    },
    {
        .section = "planning",
        .key = "build-mode",
        .text = "scene-parallel",
    },
    {
        .section = "planning",
        .key = "lp-debug",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "lp-error",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "lp-only",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "lp-fingerprint",
        .text = "false",
    },
    {
        .section = "planning",
        .key = "lp-scales",
        .text = "none",
    },
    {
        .section = "planning",
        .key = "constraint-mode",
        .text = "strict",
    },
    {
        .section = "model",
        .key = "lossless",
        .text = "false",
    },
    {
        .section = "model",
        .key = "skip-commitment",
        .text = "false",
    },
    {
        .section = "model",
        .key = "battery-energy-envelope",
        .text = "false",
    },
    {
        .section = "model",
        .key = "battery-simultaneity-check",
        .text = "true",
    },
    {
        .section = "model",
        .key = "battery-simultaneity-tol",
        .text = "1e-4",
    },
    {
        .section = "model",
        .key = "battery-mode-binary",
        .text = "false",
    },
    {
        .section = "model",
        .key = "battery-flow-mode",
        .text = "split",
    },
    {
        .section = "model",
        .key = "battery-spill-check",
        .text = "warn",
    },
    {
        .section = "model",
        .key = "battery-spill-tol",
        .text = "1e-6",
    },
    {
        .section = "model",
        .key = "demand-emin-mode",
        .text = "served",
    },
    {
        .section = "model",
        .key = "candidate-line-kvl-indicator",
        .text = "fraction",
    },
    {
        .section = "model",
        .key = "contingency-mode",
        .text = "off",
    },
    {
        .section = "model",
        .key = "contingency-auto",
        .text = "none",
    },
    {
        .section = "model",
        .key = "contingency-phases",
        .text = "operational",
    },
    {
        .section = "model",
        .key = "contingency-screening",
        .text = "lazy",
    },
    {
        .section = "model",
        .key = "contingency-rating",
        .text = "ste",
    },
    {
        .section = "model",
        .key = "contingency-tolerance",
        .text = "0.1",
    },
    {
        .section = "model",
        .key = "contingency-max-rows-per-round",
        .text = "5",
    },
    {
        .section = "model",
        .key = "contingency-max-rounds",
        .text = "20",
    },
    {
        .section = "model",
        .key = "contingency-lodf-threshold",
        .text = "1e-4",
    },
    {
        .section = "model",
        .key = "contingency-islanding",
        .text = "skip",
    },
    {
        .section = "model",
        .key = "contingency-corrective-minutes",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "contingency-copy",
        .text = "angles",
    },
    {
        .section = "model",
        .key = "contingency-min-kv",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "contingency-penalty",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "ldf-use-smax",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ldf-use-vset",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ldf-ac-check",
        .text = "off",
    },
    {
        .section = "model",
        .key = "ldf-ac-method",
        .text = "auto",
    },
    {
        .section = "model",
        .key = "ldf-ac-tolerance",
        .text = "1e-10",
    },
    {
        .section = "model",
        .key = "ldf-ac-fractional",
        .text = "scale",
    },
    {
        .section = "model",
        .key = "ldf-ac-slack",
        .text = "single",
    },
    {
        .section = "model",
        .key = "ldf-ac-threads",
        .text = "0",
    },
    {
        .section = "model",
        .key = "ldf-ac-block-stride",
        .text = "1",
    },
    {
        .section = "model",
        .key = "ldf-slp-iterations",
        .text = "8",
    },
    {
        .section = "model",
        .key = "ldf-slp-tolerance",
        .text = "1e-4",
    },
    {
        .section = "model",
        .key = "ldf-slp-obj-tolerance",
        .text = "1e-4",
    },
    {
        .section = "model",
        .key = "ldf-slp-damping",
        .text = "1.0",
    },
    {
        .section = "model",
        .key = "ldf-slp-trust-region",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "ldf-slp-fix-integers",
        .text = "true",
    },
    {
        .section = "model",
        .key = "ldf-calibrate",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ac-check",
        .text = "off",
    },
    {
        .section = "model",
        .key = "ac-check-blocks",
        .text = "selected",
    },
    {
        .section = "model",
        .key = "ac-check-block-selectors",
        .text = "peak_net_demand,solar_peak,night",
    },
    {
        .section = "model",
        .key = "ac-check-blocks-per-selector",
        .text = "1",
    },
    {
        .section = "model",
        .key = "ac-check-selection-scope",
        .text = "stage",
    },
    {
        .section = "model",
        .key = "ac-check-subset-apply",
        .text = "checked",
    },
    {
        .section = "model",
        .key = "ac-check-slack",
        .text = "headroom",
    },
    {
        .section = "model",
        .key = "ac-check-q-limits",
        .text = "true",
    },
    {
        .section = "model",
        .key = "ac-check-emit-operating-points",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ac-check-shunt-control",
        .text = "true",
    },
    {
        .section = "model",
        .key = "ac-check-shunt-dispatch",
        .text = "auto",
    },
    {
        .section = "model",
        .key = "ac-check-voltage-control",
        .text = "true",
    },
    {
        .section = "model",
        .key = "ac-check-pv-dispatched",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ac-check-tolerance",
        .text = "1e-8",
    },
    {
        .section = "model",
        .key = "ac-check-threads",
        .text = "0",
    },
    {
        .section = "model",
        .key = "ac-check-base-mva",
        .text = "100.0",
    },
    {
        .section = "model",
        .key = "ac-check-chunk-mode",
        .text = "chunked",
    },
    {
        .section = "model",
        .key = "ac-check-chunk-size",
        .text = "0",
    },
    {
        .section = "model",
        .key = "ac-check-warm-start",
        .text = "none",
    },
    {
        .section = "model",
        .key = "ac-check-warm-max-iterations",
        .text = "30",
    },
    {
        .section = "model",
        .key = "ac-check-vmin-floor",
        .text = "0.7",
    },
    {
        .section = "model",
        .key = "ac-check-lindistflow",
        .text = "skip",
    },
    {
        .section = "model",
        .key = "ac-check-validator",
        .text = "power_flow",
    },
    {
        .section = "model",
        .key = "ac-check-linear-solver",
        .text = "auto",
    },
    {
        .section = "model",
        .key = "ac-check-lu-pivot-mode",
        .text = "relative",
    },
    {
        .section = "model",
        .key = "ac-check-lu-growth-limit",
        .text = "1e8",
    },
    {
        .section = "model",
        .key = "ac-check-lu-threshold-fallback",
        .text = "true",
    },
    {
        .section = "model",
        .key = "ac-check-tie-mode",
        .text = "merge",
    },
    {
        .section = "model",
        .key = "ac-check-iterations",
        .text = "5",
    },
    {
        .section = "model",
        .key = "ac-check-derate-tolerance",
        .text = "0.1",
    },
    {
        .section = "model",
        .key = "ac-check-derate-damping",
        .text = "0.5",
    },
    {
        .section = "model",
        .key = "ac-check-derate-strategy",
        .text = "monotone",
    },
    {
        .section = "model",
        .key = "ac-check-derate-freeze-after",
        .text = "2",
    },
    {
        .section = "model",
        .key = "ac-check-loss-update",
        .text = "constant",
    },
    {
        .section = "model",
        .key = "ac-check-mva-update",
        .text = "constant",
    },
    {
        .section = "model",
        .key = "ac-check-voltage-rows",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ac-check-voltage-row-cost",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "ac-check-voltage-trust-region",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "ac-check-reoptimize-investment",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ac-check-max-mip-resolves",
        .text = "40",
    },
    {
        .section = "model",
        .key = "ac-check-reactive-candidates",
        .text = "false",
    },
    {
        .section = "model",
        .key = "ac-check-reactive-step",
        .text = "10.0",
    },
    {
        .section = "model",
        .key = "ac-check-reactive-candidate-model",
        .text = "switched",
    },
    {
        .section = "model",
        .key = "ac-check-reactive-candidates-pv",
        .text = "true",
    },
    {
        .section = "model",
        .key = "ac-check-reactive-candidate-cost",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "ac-check-calibrate",
        .text = "off",
    },
    {
        .section = "model",
        .key = "ac-check-calibrate-zones",
        .text = "reserve",
    },
    {
        .section = "model",
        .key = "ac-check-calibrate-margin",
        .text = "0.0",
    },
    {
        .section = "model",
        .key = "ac-check-calibrate-slack-q",
        .text = "false",
    },
    {
        .section = "sddp",
        .key = "pass-algorithm",
        .text = "barrier",
    },
    {
        .section = "sddp",
        .key = "pass-threads",
        .text = "1",
    },
    {
        .section = "sddp",
        .key = "pass-scaling",
        .text = "automatic",
    },
    {
        .section = "cascade",
        .key = "demand-loss-estimate",
        .text = "none",
    },
    {
        .section = "cascade",
        .key = "demand-loss-scale",
        .text = "1.0",
    },
    {
        .section = "cascade",
        .key = "inherit-cuts-key-match",
        .text = "uid_or_name",
    },
    {
        .section = "cascade",
        .key = "inherit-cuts-key-mismatch",
        .text = "error",
    },
    {
        .section = "cascade",
        .key = "inherit-cuts-lb-failed",
        .text = "warn",
    },
    {
        .section = "cascade",
        .key = "inherit-cuts-lb-tol",
        .text = "1e-4",
    },
    {
        .section = "cascade",
        .key = "inherit-cuts-max-loss",
        .text = "0.10",
    },
    {
        .section = "solver",
        .key = "log-mode",
        .text = "nolog",
    },
    {
        .section = "solver",
        .key = "scaling",
        .text = "auto_equilibrated",
    },
    {
        .section = "solver",
        .key = "mip-polish",
        .text = "true",
    },
    {
        .section = "solver",
        .key = "barrier-solver",
        .text = "auto",
    },
    {
        .section = "solver",
        .key = "hipo-engine",
        .text = "auto",
    },
    {
        .section = "solver",
        .key = "mip-root-diving",
        .text = "auto",
    },
    {
        .section = "solver",
        .key = "basis-lu",
        .text = "auto",
    },
    {
        .section = "solver",
        .key = "cold-solve-without-basis",
        .text = "true",
    },
    {
        .section = "solver",
        .key = "deterministic-parallel",
        .text = "false",
    },
    {
        .section = "solver",
        .key = "accept-optimal-infeas",
        .text = "true",
    },
    {
        .section = "solver",
        .key = "reset-native-params",
        .text = "true",
    },
    {
        .section = "solver",
        .key = "mip-speed-profile",
        .text = "false",
    },
    {
        .section = "monolithic",
        .key = "solve-mode",
        .text = "monolithic",
    },
    {
        .section = "monolithic",
        .key = "barrier-solver",
        .text = "hipo",
    },
    {
        .section = "monolithic.mip-start",
        .key = "enabled",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start",
        .key = "skip-relaxation",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start",
        .key = "root-basis-cache-refresh",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start",
        .key = "root-basis-cache-algorithm",
        .text = "primal",
    },
    {
        .section = "monolithic.mip-start",
        .key = "reuse-verify-basis",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start",
        .key = "reuse-verify-solution",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.relax",
        .key = "check",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.relax",
        .key = "report-saturated",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.relax",
        .key = "on-infeasible",
        .text = "stop",
    },
    {
        .section = "monolithic.mip-start.round",
        .key = "threshold",
        .text = "0.5",
    },
    {
        .section = "monolithic.mip-start.domain-rules",
        .key = "min-up-down",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.domain-rules",
        .key = "commitment-logic",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.domain-rules.peak-injection",
        .key = "enabled",
        .text = "true",
    },
    {
        .section =
            "monolithic.mip-start.domain-rules.peak-injection.peak-window",
        .key = "start",
        .text = "18.0",
    },
    {
        .section =
            "monolithic.mip-start.domain-rules.peak-injection.peak-window",
        .key = "end",
        .text = "23.0",
    },
    {
        .section =
            "monolithic.mip-start.domain-rules.peak-injection.solar-window",
        .key = "start",
        .text = "9.0",
    },
    {
        .section =
            "monolithic.mip-start.domain-rules.peak-injection.solar-window",
        .key = "end",
        .text = "17.0",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "enabled",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "propagate",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "verify",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "repair-rounds",
        .text = "3",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "sub-mip",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "elastic-algorithm",
        .text = "barrier",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "verify-crossover",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "verify-unclear-retry",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "verify-accept-tol",
        .text = "1e-8",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "elastic-crossover",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "polish-vertex",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "polish-algorithm",
        .text = "dual",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "repair-by-unit",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.dive",
        .key = "repair-move-tol",
        .text = "1e-4",
    },
    {
        .section = "monolithic.mip-start.scip-repair",
        .key = "enabled",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.unserved-guard",
        .key = "enabled",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.unserved-guard",
        .key = "drop-on-fail",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.unserved-guard",
        .key = "tolerance",
        .text = "1e-3",
    },
    {
        .section = "monolithic.mip-start.unserved-guard",
        .key = "repair-rounds",
        .text = "3",
    },
    {
        .section = "monolithic.mip-start.unserved-guard",
        .key = "rerun-unguarded",
        .text = "false",
    },
    {
        .section = "monolithic.mip-start.unserved-check",
        .key = "enabled",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.unserved-check",
        .key = "tighten",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.unserved-check",
        .key = "max-rounds",
        .text = "3",
    },
    {
        .section = "monolithic.mip-start.unserved-check",
        .key = "gap-fraction",
        .text = "0.5",
    },
    {
        .section = "monolithic.mip-start.unserved-check",
        .key = "min-gap",
        .text = "1e-6",
    },
    {
        .section = "monolithic.mip-start.unserved-check",
        .key = "min-unserved",
        .text = "1e-3",
    },
    {
        .section = "monolithic.mip-start.unserved-check",
        .key = "tolerance",
        .text = "1e-6",
    },
    {
        .section = "monolithic.mip-start.skip-proven",
        .key = "enabled",
        .text = "true",
    },
    {
        .section = "monolithic.mip-start.skip-proven",
        .key = "gap-factor",
        .text = "0.5",
    },
    {
        .section = "lp-matrix",
        .key = "lp-coeff-ratio-threshold",
        .text = "1e7",
    },
    {
        .section = "lp-matrix",
        .key = "fast-sqrt-method",
        .text = "ieee_halve",
    },
    {
        .section = "lp-matrix",
        .key = "ruiz-max-iterations",
        .text = "5",
    },
    {
        .section = "lp-matrix",
        .key = "ruiz-tolerance",
        .text = "1e-3",
    },
    {
        .section = "lp-matrix",
        .key = "pin-logic-rows",
        .text = "false",
    },
    {
        .section = "lp-matrix",
        .key = "drop-tiny-cut-coeffs",
        .text = "true",
    },
    {
        .section = "lp-matrix",
        .key = "cut-coeff-raw-rel-eps",
        .text = "1e-9",
    },
    {
        .section = "lp-matrix",
        .key = "water-dual-target",
        .text = "0.0",
    },
    {
        .section = "lp-matrix",
        .key = "water-dual-clamp",
        .text = "1e3",
    },
    {
        .section = "lp-matrix",
        .key = "kvl-row-scale",
        .text = "false",
    },
    {
        .section = "lp-matrix",
        .key = "kvl-row-clamp",
        .text = "100.0",
    },
    {
        .section = "lp-matrix",
        .key = "compute-stats",
        .text = "false",
    },
    {
        .section = "lp-matrix",
        .key = "label-meta-without-names",
        .text = "false",
    },
    {
        .section = "lp-matrix",
        .key = "share-label-meta",
        .text = "true",
    },
    {
        .section = "lp-matrix",
        .key = "deferred-label-check",
        .text = "true",
    },
    {
        .section = "lp-matrix",
        .key = "drop-element-collections",
        .text = "true",
    },
    {
        .section = "lp-matrix",
        .key = "output-plan-max-cells",
        .text = "1024",
    },
    {
        .section = "lp-matrix",
        .key = "output-plan-storage",
        .text = "compressed",
    },
    {
        .section = "lp-matrix",
        .key = "aperture-resident-collections",
        .text = "true",
    },
    {
        .section = "lp-matrix.validation",
        .key = "enable",
        .text = "true",
    },
    {
        .section = "lp-matrix.validation",
        .key = "coeff-warn-max",
        .text = "1e10",
    },
    {
        .section = "lp-matrix.validation",
        .key = "coeff-warn-min",
        .text = "1e-10",
    },
    {
        .section = "lp-matrix.validation",
        .key = "bound-warn-max",
        .text = "1e12",
    },
    {
        .section = "lp-matrix.validation",
        .key = "rhs-warn-max",
        .text = "1e12",
    },
    {
        .section = "lp-matrix.validation",
        .key = "obj-warn-max",
        .text = "1e10",
    },
    {
        .section = "lp-matrix.validation",
        .key = "max-warnings-per-kind",
        .text = "50",
    },
    {
        .section = "lp-matrix.validation",
        .key = "non-finite-fatal",
        .text = "true",
    },
    {
        .section = "lp-matrix.validation",
        .key = "aggregate-warnings",
        .text = "true",
    },
    {
        .section = "lp-matrix.validation",
        .key = "warn-structural-free",
        .text = "false",
    },
    {
        .section = "sanity",
        .key = "enable",
        .text = "true",
    },
    {
        .section = "sanity",
        .key = "reward-fail-cost-ratio",
        .text = "1.0",
    },
    {
        .section = "sanity",
        .key = "profile-tolerance",
        .text = "1e-6",
    },
    {
        .section = "sanity",
        .key = "line-x-outlier-factor",
        .text = "50.0",
    },
    {
        .section = "sanity",
        .key = "line-x-min-class-size",
        .text = "5",
    },
    {
        .section = "sanity",
        .key = "line-x-pu-max",
        .text = "5.0",
    },
    {
        .section = "sanity",
        .key = "line-xr-max",
        .text = "100.0",
    },
    {
        .section = "sanity",
        .key = "transformer-xr-max",
        .text = "300.0",
    },
    {
        .section = "sanity",
        .key = "max-offenders",
        .text = "5",
    },
    {
        .section = "sanity",
        .key = "seepage-check",
        .text = "warn",
    },
    {
        .section = "sanity",
        .key = "seepage-tolerance",
        .text = "1e-3",
    },
    {
        .section = "sanity",
        .key = "hydro-factor-tolerance",
        .text = "0.01",
    },
    {
        .section = "sanity",
        .key = "state-bound-rule-check",
        .text = "true",
    },
    {
        .section = "sanity",
        .key = "validation-threads",
        .text = "0",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "enable",
        .text = "true",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-file-bytes",
        .text = "67108864",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-statements",
        .text = "1000000",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-expression-tokens",
        .text = "1000000",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-nesting-depth",
        .text = "256",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-identifier-length",
        .text = "256",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-string-length",
        .text = "4096",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-expansion-size",
        .text = "1000000",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "max-abs-value",
        .text = "1e15",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "reject-reserved-names",
        .text = "true",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "reject-trivial-constraints",
        .text = "true",
    },
    {
        .section = "sanity.pampl-limits",
        .key = "require-utf8",
        .text = "true",
    },
    {
        .section = "input",
        .key = "csv-delimiter",
        .text = "auto",
    },
    {
        .section = "input",
        .key = "csv-decimal",
        .text = "auto",
    },
    {
        .section = "input",
        .key = "null-cells",
        .text = "error",
    },
    {
        .section = "input",
        .key = "missing-rows",
        .text = "warn",
    },
    {
        .section = "input",
        .key = "missing-cuts-file",
        .text = "error",
    },
    {
        .section = "input",
        .key = "long-index-build",
        .text = "sorted",
    },
    {
        .section = "input",
        .key = "schedule-value-cache",
        .text = "true",
    },
    {
        .section = "input",
        .key = "uc-expression-cache",
        .text = "true",
    },
    {
        .section = "integrity",
        .key = "manifest",
        .text = "false",
    },
    {
        .section = "integrity",
        .key = "fingerprint-level",
        .text = "0",
    },
    {
        .section = "integrity",
        .key = "deterministic",
        .text = "false",
    },
    {
        .section = "integrity",
        .key = "cut-verify",
        .text = "warn",
    },
    {
        .section = "integrity",
        .key = "cut-text-output",
        .text = "false",
    },
    {
        .section = "integrity",
        .key = "cascade-cut-seal",
        .text = "true",
    },
    {
        .section = "integrity",
        .key = "cascade-cut-seal-digest",
        .text = "file",
    },
    {
        .section = "integrity",
        .key = "cut-page-checksum",
        .text = "true",
    },
    {
        .section = "integrity",
        .key = "hot-start-cut-verify",
        .text = "warn",
    },
    {
        .section = "integrity",
        .key = "hot-start-cut-splice",
        .text = "auto",
    },
    {
        .section = "integrity",
        .key = "hot-start-cut-target-discount",
        .text = "stage",
    },
    {
        .section = "integrity",
        .key = "security-checks",
        .text = "auto",
    },
    {
        .section = "integrity",
        .key = "input-verify",
        .text = "warn",
    },
    {
        .section = "integrity",
        .key = "encrypt-outputs",
        .text = "false",
    },
    {
        .section = "integrity",
        .key = "confidential-audit",
        .text = "sealed",
    },
    {
        .section = "integrity",
        .key = "require-bidder-signature",
        .text = "true",
    },
    {
        .section = "gas",
        .key = "gas-specific-gravity",
        .text = "0.6",
    },
    {
        .section = "gas",
        .key = "gas-temperature",
        .text = "288.15",
    },
    {
        .section = "gas",
        .key = "compressibility",
        .text = "0.9",
    },
    {
        .section = "gas",
        .key = "slp-iterations",
        .text = "0",
    },
    {
        .section = "gas",
        .key = "slp-tolerance",
        .text = "1e-4",
    },
    {
        .section = "gas",
        .key = "slp-damping",
        .text = "0.5",
    },
    {
        .section = "gas",
        .key = "slp-min-flow",
        .text = "1e-3",
    },
    {
        .section = "gas",
        .key = "slp-initial-flow",
        .text = "0.1",
    },
    {
        .section = "gas",
        .key = "slp-proximal-cost",
        .text = "1e-6",
    },
    {
        .section = "gas",
        .key = "linepack-cyclic",
        .text = "true",
    },
    {
        .section = "reserve-market",
        .key = "clearing-rule",
        .text = "hard_priority",
    },
    {
        .section = "reserve-market",
        .key = "priority-rhs",
        .text = "committed",
    },
    {
        .section = "reserve-market",
        .key = "epsilon",
        .text = "0.1",
    },
    {
        .section = "reserve-market",
        .key = "bid-cost",
        .text = "scaled",
    },
    {
        .section = "reserve-market",
        .key = "semicontinuous",
        .text = "true",
    },
    {
        .section = "reserve-market",
        .key = "settlement",
        .text = "true",
    },
    {
        .section = "reserve-market",
        .key = "settlement-nonbidder-cost",
        .text = "1e-3",
    },
    {
        .section = "reserve-market",
        .key = "cap-margin",
        .text = "0.0",
    },
    {
        .section = "reserve-market",
        .key = "offer-time-scope",
        .text = "true",
    },
    {
        .section = "reserve-market",
        .key = "offer-quantity-source",
        .text = "availability",
    },
    {
        .section = "reserve-market",
        .key = "raw-bands",
        .text = "first",
    },
    {
        .section = "reserve-market",
        .key = "raw-zero-price",
        .text = "keep",
    },
    {
        .section = "reserve-market",
        .key = "raw-invalid-rows",
        .text = "error",
    },
    {
        .section = "reserve-market",
        .key = "raw-invalid-rows-confidential",
        .text = "discard",
    },
    {
        .section = "reserve-market",
        .key = "raw-hour-base",
        .text = "0",
    },
    {
        .section = "reserve-market",
        .key = "publish-requirement-dual",
        .text = "false",
    },
    {
        .section = "future-cost",
        .key = "mode",
        .text = "separated",
    },
    {
        .section = "future-cost",
        .key = "sharing",
        .text = "per_scene",
    },
    {
        .section = "future-cost",
        .key = "iteration-limit",
        .text = "0",
    },
    {
        .section = "future-cost",
        .key = "cut-filter",
        .text = "none",
    },
    {
        .section = "future-cost",
        .key = "missing-cut-var-mode",
        .text = "skip_coeff",
    },
    {
        .section = "future-cost",
        .key = "valuation",
        .text = "end_of_horizon",
    },
    {
        .section = "future-cost",
        .key = "mean-shift",
        .text = "true",
    },
    {
        .section = "future-cost",
        .key = "single-cut-equality",
        .text = "true",
    },
    {
        .section = "future-cost",
        .key = "use-user-alpha",
        .text = "false",
    },
    {
        .section = "future-cost",
        .key = "cut-splice",
        .text = "auto",
    },
    {
        .section = "future-cost",
        .key = "cut-missing-state",
        .text = "drop",
    },
    {
        .section = "future-cost",
        .key = "cut-target-discount",
        .text = "stage",
    },
    {
        .section = "future-cost",
        .key = "load-feasibility-cuts",
        .text = "false",
    },
    {
        .section = "simulation",
        .key = "kappa-warning",
        .text = "warn",
    },
    {
        .section = "simulation",
        .key = "kappa-threshold",
        .text = "1e9",
    },
});

[[nodiscard]] std::string group_file_text()
{
  const std::ifstream in(fs::path {GTOPT_TEST_SHARE_DIR}
                         / "gtopt-defaults.conf");
  REQUIRE(in.good());
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

/// The file with the value of `[section] key` replaced by @p value.
[[nodiscard]] std::string group_with_value(const std::string& body,
                                           std::string_view section,
                                           std::string_view key,
                                           std::string_view value)
{
  const auto head = "\n[" + std::string {section} + "]\n";
  const auto sec = body.find(head);
  REQUIRE(sec != std::string::npos);
  const auto entry = "\n" + std::string {key} + " = ";
  const auto pos = body.find(entry, sec);
  REQUIRE(pos != std::string::npos);
  const auto from = pos + entry.size();
  std::string out = body;
  out.replace(from, body.find('\n', from) - from, value);
  return out;
}

[[nodiscard]] std::string group_load_error(const fs::path& dir,
                                           const std::string& body)
{
  const auto path = dir / "defaults.conf";
  {
    std::ofstream out(path, std::ios::binary);
    out << body;
  }
  const auto r = load_defaults_file(path, {});
  return r ? std::string {} : r.error();
}

}  // namespace

TEST_CASE("defaults file: values of the option groups")  // NOLINT
{
  const auto& d = builtin_defaults();
  for (const auto& e : k_group_defaults) {
    CAPTURE(e.section);
    CAPTURE(e.key);
    const auto i = d.find(e.section, e.key);
    REQUIRE(i.has_value());
    CHECK(d.text(i.value_or(0)) == e.text);
  }
}

TEST_CASE("defaults file: a bad value of any entry is rejected")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("defaults_groups");
  const auto body = group_file_text();
  REQUIRE(group_load_error(dir, body).empty());

  for (const auto& spec : k_default_specs) {
    CAPTURE(spec.section);
    CAPTURE(spec.key);
    const auto where =
        "[" + std::string {spec.section} + "] " + std::string {spec.key};
    const bool free_text =
        spec.type == DefaultType::string && spec.choices.empty();
    // free text: only the empty value is wrong
    CHECK(group_load_error(
              dir,
              group_with_value(
                  body, spec.section, spec.key, free_text ? "" : "@bad@"))
              .contains(where));

    const bool number =
        spec.type == DefaultType::integer || spec.type == DefaultType::real;
    if (number && spec.min >= 0.0) {
      CHECK(group_load_error(
                dir, group_with_value(body, spec.section, spec.key, "-1"))
                .contains("out of range"));
    }
    if (number && spec.max <= 1.0) {
      CHECK(group_load_error(
                dir, group_with_value(body, spec.section, spec.key, "2"))
                .contains("out of range"));
    }
  }
  fs::remove_all(dir);
}

TEST_CASE("defaults file: file_only ranges do not check the case")  // NOLINT
{
  // The range of a `file_only` entry protects the file only: a value of
  // the case keeps the checks it had before the entry existed.
  PlanningOptions opts;
  opts.model_options.contingency_max_rows_per_round = 0;
  const std::array layers {
      OptionLayer {
          .name = "planning JSON",
          .json = planning_options_to_json(opts),
      },
  };
  CHECK(check_option_ranges(layers).empty());

  // an older entry without the flag is still checked
  opts.model_options.demand_fail_cost = -1.0;
  const std::array checked {
      OptionLayer {
          .name = "planning JSON",
          .json = planning_options_to_json(opts),
      },
  };
  CHECK(check_option_ranges(checked).size() == 1);
}

TEST_CASE("defaults file: engine structs hold the file values")  // NOLINT
{
  const SDDPOptions engine;
  const PlanningOptionsLP resolved {PlanningOptions {}};
  CHECK(engine.elastic_penalty
        == doctest::Approx(resolved.sddp_elastic_penalty()));
  CHECK(engine.elastic_filter_mode == resolved.sddp_elastic_mode_enum());
  CHECK(engine.cut_coeff_eps == doctest::Approx(resolved.sddp_cut_coeff_eps()));
  CHECK(engine.forward_infeas_rollback
        == resolved.sddp_forward_infeas_rollback());
  CHECK(engine.aperture_timeout
        == doctest::Approx(resolved.sddp_aperture_timeout()));
  CHECK(engine.aperture_use_manual_clone
        == resolved.sddp_aperture_use_manual_clone());
  CHECK(engine.low_memory_mode == resolved.sddp_low_memory());

  // the monolithic boundary-cut loader keeps every coefficient (its
  // options set 0 explicitly), the SDDP default does not
  CHECK(engine.cut_coeff_eps > 0.0);

  const auto ac = AcCheckConfig::from(ModelOptions {});
  CHECK(ac.mode == AcCheckMode::off);
  CHECK(ac.blocks == AcCheckBlocks::selected);
}

TEST_CASE("defaults file: LpValidationOptions::resolved")  // NOLINT
{
  LpValidationOptions user;
  user.coeff_warn_max = 123.0;
  const auto r = user.resolved();
  CHECK(r.coeff_warn_max.value_or(-1.0) == doctest::Approx(123.0));
  CHECK(r.enable.has_value());
  CHECK(r.enable.value_or(false) == user.effective_enable());
  CHECK(r.rhs_warn_max.value_or(-1.0)
        == doctest::Approx(user.effective_rhs_warn_max()));
  CHECK(r.non_finite_fatal.value_or(false)
        == user.effective_non_finite_fatal());
  CHECK(r.max_warnings_per_kind.value_or(-1)
        == user.effective_max_warnings_per_kind());
}

TEST_CASE("defaults file: solver options of a solve")  // NOLINT
{
  // LinearInterface gives the backend the file value of the options that
  // nobody set, and never replaces a value of the caller.
  LinearInterface li;
  const auto x = li.add_col(SparseCol {
      .uppb = 4.0,
      .cost = 1.0,
  });
  SparseRow row {
      .lowb = 1.0,
      .uppb = 10.0,
  };
  row[x] = 1.0;
  [[maybe_unused]] const auto row_index = li.add_row(row);

  SolverOptions opts;
  opts.reset_native_params = false;
  REQUIRE(li.initial_solve(opts).has_value());
  const auto& used = li.last_solver_options();
  CHECK_FALSE(used.reset_native_params.value_or(true));
  CHECK(used.accept_optimal_infeas
        == DefaultRef<bool> {"solver", "accept-optimal-infeas"}.value());
  CHECK(used.deterministic_parallel
        == DefaultRef<bool> {"solver", "deterministic-parallel"}.value());
  // "not given" stays visible for the options whose absence means something
  CHECK_FALSE(used.dual_pricing.has_value());
}
