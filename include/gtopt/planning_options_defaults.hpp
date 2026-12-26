/**
 * @file      planning_options_defaults.hpp
 * @brief     Defaults-file schema of the `[planning]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[planning]`
 * section of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/planning_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_planning_default_specs {
    defaults_spec::string("planning", "input-directory", "Root directory of the input tables (relative to the case)"),
    defaults_spec::enumeration<DataFormat>("planning", "input-format", "Preferred format of input tables without an extension"),
    defaults_spec::string("planning", "output-directory", "Directory of the solution files"),
    defaults_spec::enumeration<DataFormat>("planning", "output-format", "Format of the solution files (a build without Arrow uses csv)"),
    defaults_spec::enumeration<CompressionCodec>("planning", "output-compression", "Codec of the Parquet solution files"),
    defaults_spec::integer("planning", "output-compression-level", defaults_range::any, "", "Codec level under output_compression = zstd (other codecs use their own default)"),
    defaults_spec::enumeration<CompressionCodec>("planning", "lp-compression", "Codec of the LP / MPS model files (none = plain files)"),
    defaults_spec::boolean("planning", "use-uid-fname", "Use element uids instead of names in output file and column names"),
    defaults_spec::real("planning", "annual-discount-rate", defaults_range::any, "1/year", "Annual discount rate (deprecated location of simulation.annual_discount_rate)"),
    defaults_spec::integer("planning", "output-round-decimals", defaults_range::any, "", "Decimals kept in the solution values: 1 to 7 = float32, 8 or more = float64, 0 or less = no rounding"),
    defaults_spec::boolean("planning", "output-drop-rounded-zeros", "A sparse stream drops rows whose stored value is 0 after rounding"),
    defaults_spec::boolean("planning", "output-write-empty", "Write a file for every stream, also when it has no rows"),
    defaults_spec::integer("planning", "output-mantissa-bits", defaults_range::between(1.0, 53.0), "bit", "Mantissa bits kept under output_precision = bits"),
    defaults_spec::enumeration<OutputPartition>("planning", "output-partition", "Files per solution stream: one per scene, or one per scene and phase"),
    defaults_spec::integer("planning", "output-buffer-cells", defaults_range::at_least(1.0), "", "Most (scene, phase) cells pending in a per_scene write-out (what 0 = automatic resolves to)"),
    defaults_spec::integer("planning", "output-row-group-rows", defaults_range::non_negative, "", "Rows of a Parquet row group under per_scene (0 = one row group per phase)"),
    defaults_spec::enumeration<OutputKeyEncoding>("planning", "output-key-encoding", "Parquet encoding of the key columns"),
    defaults_spec::enumeration<OutputValueEncoding>("planning", "output-value-encoding", "Parquet encoding of the value column"),
    defaults_spec::boolean("planning", "output-probe-overlap", "Start the first cells of a per_scene write-out together with the probe cells"),
    defaults_spec::boolean("planning", "output-flush-parallel", "Write the ready files of a per_scene write-out as parallel tasks"),
    defaults_spec::enumeration<OutputFsync>("planning", "output-fsync", "Which output files are flushed to disk with fsync"),
    defaults_spec::boolean("planning", "output-preflight", "Check before the solve that the output directory can be written"),
    defaults_spec::integer("planning", "output-min-free-mb", defaults_range::any, "MiB", "Free disk space below which the pre-flight check warns (0 or less = no warning)"),
    defaults_spec::boolean("planning", "keep-partial-outputs", "Keep the staged output files of a run that failed"),
    defaults_spec::boolean("planning", "output-anonymous-staging", "Stage output files without a name in the directory until they are complete"),
    defaults_spec::boolean("planning", "output-usage-metrics", "Write the per-block usage-accounting streams"),
    defaults_spec::boolean("planning", "output-dense-integer", "Write the zeros of integer columns too"),
    defaults_spec::boolean("planning", "output-dense-continuous", "Write the zeros of the continuous columns and of the costs too"),
    defaults_spec::enumeration<SignalHandling>("planning", "signal-handling", "What the binary does on SIGINT / SIGTERM"),
    defaults_spec::boolean("planning", "time-limits-count-suspended", "Count suspended time in gtopt's own time limits"),
    defaults_spec::enumeration<MethodType>("planning", "method", "Planning method"),
    defaults_spec::enumeration<BuildMode>("planning", "build-mode", "How the LP cells are built"),
    defaults_spec::boolean("planning", "lp-debug", "Write the LP files of the solve"),
    defaults_spec::boolean("planning", "lp-error", "Write the LP file of an infeasible cell"),
    defaults_spec::boolean("planning", "lp-only", "Build the LP and stop before the solve"),
    defaults_spec::boolean("planning", "lp-fingerprint", "Write the structural fingerprint of the LP"),
    defaults_spec::enumeration<LpScalesLevel>("planning", "lp-scales", "Report of the LP coefficient scales"),
    defaults_spec::enumeration<ConstraintMode>("planning", "constraint-mode", "What an unresolved user constraint does"),
};
// clang-format on

}  // namespace gtopt
