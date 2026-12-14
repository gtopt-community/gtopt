/**
 * @file      planning_enums.hpp
 * @brief     Named enum types for planning options
 * @date      2026-03-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines all enum types used by PlanningOptions.  Extracted from
 * planning_options.hpp so that the struct definition stays focused on
 * the option fields.
 */

#pragma once

#include <array>
#include <cstdint>
#include <format>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/enum_option.hpp>
#include <gtopt/signal_handling.hpp>

namespace gtopt
{

// --- MethodType -------------------------------------------------------------

/**
 * @brief Top-level solver selection: monolithic LP, SDDP, or cascade.
 */
enum class MethodType : uint8_t
{
  monolithic = 0,  ///< Single monolithic LP/MIP (default)
  sddp = 1,  ///< Stochastic Dual Dynamic Programming decomposition
  cascade = 2,  ///< Cascade: Benders -> guided SDDP -> free SDDP
};

inline constexpr auto method_type_entries =
    std::to_array<EnumEntry<MethodType>>({
        {.name = "monolithic", .value = MethodType::monolithic},
        {.name = "sddp", .value = MethodType::sddp},
        {.name = "cascade", .value = MethodType::cascade},
    });

[[nodiscard]] constexpr auto enum_entries(MethodType /*tag*/) noexcept
{
  return std::span {method_type_entries};
}

// --- BuildMode --------------------------------------------------------------

/**
 * @brief How `PlanningLP::create_systems` assembles per-cell SystemLPs.
 *
 * Three granularities of LP build, trading pool overhead against concurrency:
 *
 * - `serial`:          build every cell in the calling thread with no
 *                        pool, no build buffer, no futures.  Honest serial
 *                        baseline; also useful when you want deterministic
 *                        ordering for debugging.  `--cpu-factor` is
 *                        ignored.  CLI string: `"serial"`.
 *
 * - `scene_parallel` (default): submit one task per scene; each task builds
 *                        all of that scene's phases sequentially into its
 *                        own `phase_systems_t`, resolves cross-phase links,
 *                        and writes the result into its slot of
 *                        `all_systems` on completion.  Pre-00c605d7 default
 *                        and current default — coarser granularity, lower
 *                        pool-submit and malloc-arena contention, better
 *                        per-worker cache locality.
 *                        CLI string: `"scene-parallel"`.
 *
 * - `full_parallel`:  dispatch every (scene × phase) cell through an
 *                        `AdaptiveWorkPool` so every cell builds
 *                        concurrently (post-00c605d7 mode).  Maximum
 *                        concurrency but pays a per-cell build-buffer +
 *                        move-merge overhead; opt in with
 *                        `--build-mode full-parallel` when the case is
 *                        fine-grained enough to amortise that cost.
 *                        CLI string: `"full-parallel"`.
 *
 * `--cpu-factor` sizes the work pool for both parallel modes and is
 * ignored under `serial`.  Alternate names using underscores
 * (`"full_parallel"`, `"scene_parallel"`) are accepted as aliases.
 */
enum class BuildMode : uint8_t
{
  serial = 0,  ///< No pool; build all cells in the calling thread
  scene_parallel = 1,  ///< Parallel by scene; phases sequential (default)
  full_parallel = 2,  ///< Parallel by (scene × phase) cell via WorkPool
  direct_parallel = 3,  ///< Parallel by (scene × phase) cell via jthreads
};

inline constexpr auto build_mode_entries = std::to_array<EnumEntry<BuildMode>>({
    {.name = "serial", .value = BuildMode::serial},
    {.name = "scene-parallel", .value = BuildMode::scene_parallel},
    {
        .name = "scene_parallel",
        .value = BuildMode::scene_parallel,
        .is_alias = true,
    },
    {.name = "full-parallel", .value = BuildMode::full_parallel},
    {
        .name = "full_parallel",
        .value = BuildMode::full_parallel,
        .is_alias = true,
    },
    {.name = "direct-parallel", .value = BuildMode::direct_parallel},
    {
        .name = "direct_parallel",
        .value = BuildMode::direct_parallel,
        .is_alias = true,
    },
});

[[nodiscard]] constexpr auto enum_entries(BuildMode /*tag*/) noexcept
{
  return std::span {build_mode_entries};
}

// --- DataFormat -------------------------------------------------------------

/**
 * @brief File format for input/output data files.
 */
enum class DataFormat : uint8_t
{
  parquet = 0,  ///< Apache Parquet columnar format (default)
  csv = 1,  ///< Comma-separated values
};

inline constexpr auto data_format_entries =
    std::to_array<EnumEntry<DataFormat>>({
        {.name = "parquet", .value = DataFormat::parquet},
        {.name = "csv", .value = DataFormat::csv},
    });

[[nodiscard]] constexpr auto enum_entries(DataFormat /*tag*/) noexcept
{
  return std::span {data_format_entries};
}

// Solution output is long-only — one row per non-zero (scenario, stage,
// block, uid, value) cell.  The legacy wide layout (one `uid:N` column per
// element) and its `OutputLayout` selector were removed; convert long files
// to wide externally if a wide shape is ever needed.

// --- CompressionCodec -------------------------------------------------------

/**
 * @brief Compression codec for file I/O and in-memory compression.
 *
 * Used for both output files (Parquet/CSV) and in-memory LP snapshots
 * (low_memory compress mode).  For in-memory use, `auto_select` resolves
 * to zstd (level 1), the best ratio at negligible decompress cost.
 */
enum class CompressionCodec : uint8_t
{
  uncompressed = 0,  ///< No compression
  gzip = 1,  ///< gzip compression
  zstd = 2,  ///< Zstandard compression (default for `lp_compression`)
  lz4 = 3,  ///< LZ4 compression (fastest in-memory option)
  bzip2 = 4,  ///< bzip2 compression (file I/O only)
  xz = 5,  ///< xz/LZMA compression (file I/O only)
  snappy = 6,  ///< Snappy compression (fast Parquet `output_compression`)
  brotli = 7,  ///< Brotli compression (Arrow/Parquet only)
  lzo = 8,  ///< LZO compression (Arrow/Parquet only)
  auto_select = 9,  ///< In-memory default: resolves to zstd level 1
};

inline constexpr auto compression_codec_entries =
    std::to_array<EnumEntry<CompressionCodec>>({
        {.name = "uncompressed", .value = CompressionCodec::uncompressed},
        {
            .name = "none",
            .value = CompressionCodec::uncompressed,
            .is_alias = true,
        },
        {.name = "gzip", .value = CompressionCodec::gzip},
        {.name = "zstd", .value = CompressionCodec::zstd},
        {.name = "lz4", .value = CompressionCodec::lz4},
        {.name = "bzip2", .value = CompressionCodec::bzip2},
        {.name = "xz", .value = CompressionCodec::xz},
        {.name = "snappy", .value = CompressionCodec::snappy},
        {.name = "brotli", .value = CompressionCodec::brotli},
        {.name = "lzo", .value = CompressionCodec::lzo},
        {.name = "auto", .value = CompressionCodec::auto_select},
    });

[[nodiscard]] constexpr auto enum_entries(CompressionCodec /*tag*/) noexcept
{
  return std::span {compression_codec_entries};
}

// --- OutputPartition
// -----------------------------------------------------------

/**
 * @brief On-disk layout of the per-element result streams.
 *
 * Both layouts keep one hive-partitioned dataset directory per stream,
 * `<Class>/<field>_<kind>.parquet/` (CSV: `<Class>/<field>_<kind>_s<S>...`),
 * so a reader that opens the directory as a hive dataset sees the same
 * columns (`scenario, stage, block, uid, value, phase, scene`) either way.
 *
 * - `per_phase`: one file per (stream, scene, phase),
 *   `scene=<S>/phase=<P>/part.parquet` (CSV `_s<S>_p<P>.csv`); the
 *   default until 2026-12.
 * - `per_scene` (default): one file per (stream, scene),
 *   `scene=<S>/part.parquet` (CSV `_s<S>.csv`), one row group per phase
 *   in phase order and an explicit int32 `phase` column: ~num_phases x
 *   fewer files.
 */
enum class OutputPartition : uint8_t
{
  per_phase = 0,  ///< one file per (stream, scene, phase)
  per_scene = 1,  ///< one file per (stream, scene), row group per phase
                  ///< (default)
};

inline constexpr auto output_partition_entries =
    std::to_array<EnumEntry<OutputPartition>>({
        {.name = "per_phase", .value = OutputPartition::per_phase},
        {.name = "per_scene", .value = OutputPartition::per_scene},
    });

[[nodiscard]] constexpr auto enum_entries(OutputPartition /*tag*/) noexcept
{
  return std::span {output_partition_entries};
}

// --- OutputKeyEncoding -------------------------------------------------------

/**
 * @brief Parquet encoding of the int32 key columns of the result streams
 *        (`scenario`, `stage`, `block`, `uid`, `phase`; JSON
 *        `output_key_encoding`).
 *
 * - `dictionary`: Parquet's default dictionary + RLE encoding (the former
 *   writer).  Every row group carries its own dictionary page per column.
 * - `delta` (default): `DELTA_BINARY_PACKED`, no dictionary.  The keys are
 *   sorted or slowly varying runs, which delta packing stores in a few
 *   bits per row without a per-row-group dictionary (CEN 2y: key bytes
 *   2.5x smaller).  Every Parquet reader of the project (pyarrow, polars,
 *   DuckDB, Arrow C++) decodes it.
 */
enum class OutputKeyEncoding : uint8_t
{
  dictionary = 0,  ///< dictionary + RLE (former writer)
  delta = 1,  ///< DELTA_BINARY_PACKED (default)
};

inline constexpr auto output_key_encoding_entries =
    std::to_array<EnumEntry<OutputKeyEncoding>>({
        {.name = "dictionary", .value = OutputKeyEncoding::dictionary},
        {.name = "delta", .value = OutputKeyEncoding::delta},
    });

[[nodiscard]] constexpr auto enum_entries(OutputKeyEncoding /*tag*/) noexcept
{
  return std::span {output_key_encoding_entries};
}

// --- OutputValueEncoding -----------------------------------------------------

/**
 * @brief Parquet encoding of the `value` column of the result streams
 *        (JSON `output_value_encoding`).  The column never uses a
 *        dictionary (nearly every value is distinct).
 *
 * - `auto` (default): `plain`, except `byte_stream_split` for a float64
 *   column whose mantissa is trimmed to <= 20 bits (`output_precision =
 *   bits`, `output_mantissa_bits <= 20`).
 * - `plain`: the IEEE bytes in row order.  Rows are element-major inside
 *   a phase, so a unit at the same output in consecutive blocks repeats
 *   4-byte words that zstd matches; on float32 data this beat the split
 *   by 10 % (CEN 2y).
 * - `byte_stream_split`: byte k of every value together (the former
 *   writer).  Wins only when the low mantissa bytes are zero runs (a
 *   float64 trimmed to <= 20 bits: 1 % smaller); on full float64 plain
 *   was 16 % smaller, on 24-bit trimmed 3 % (CEN 2y, new layout).
 */
enum class OutputValueEncoding : uint8_t
{
  auto_select = 0,  ///< plain; split for float64 trimmed to <= 20 bits
  plain = 1,
  byte_stream_split = 2,  ///< the former writer
};

inline constexpr auto output_value_encoding_entries =
    std::to_array<EnumEntry<OutputValueEncoding>>({
        {.name = "auto", .value = OutputValueEncoding::auto_select},
        {.name = "plain", .value = OutputValueEncoding::plain},
        {.name = "byte_stream_split",
         .value = OutputValueEncoding::byte_stream_split},
    });

[[nodiscard]] constexpr auto enum_entries(OutputValueEncoding /*tag*/) noexcept
{
  return std::span {output_value_encoding_entries};
}

// --- OutputPrecision ---------------------------------------------------------

/**
 * @brief How the result-stream values are stored (JSON `output_precision`).
 *
 * - `float32` (the default, as `output_round_decimals` 1..7 always gave):
 *   round to `output_round_decimals` decimals, store float32 (24
 *   significant bits, relative error <= 2^-24 ~ 6e-8 plus the decimal
 *   grid).
 * - `bits`: float64 with the mantissa rounded (to nearest, ties to even)
 *   to `output_mantissa_bits` significant bits (default 24, the float32
 *   precision with the float64 range: no underflow below 1e-38, no
 *   overflow); `output_round_decimals` is only an absolute zero floor
 *   (|x| < 0.5 * 10^-d is stored as 0).  The zeroed low mantissa bytes
 *   compress to nothing under byte_stream_split + zstd.
 * - `full`: float64, every bit of the solver value (no rounding).
 *
 * Unset: the former rule of `output_round_decimals` alone (`1..7`:
 * float32, `>= 8`: float64 rounded to d decimals, `<= 0`: full float64).
 */
enum class OutputPrecision : uint8_t
{
  float32 = 0,  ///< decimals + float32 (default)
  bits = 1,  ///< float64, mantissa rounded to N significant bits
  full = 2,  ///< float64, unrounded
};

inline constexpr auto output_precision_entries =
    std::to_array<EnumEntry<OutputPrecision>>({
        {.name = "float32", .value = OutputPrecision::float32},
        {.name = "bits", .value = OutputPrecision::bits},
        {.name = "full", .value = OutputPrecision::full},
    });

[[nodiscard]] constexpr auto enum_entries(OutputPrecision /*tag*/) noexcept
{
  return std::span {output_precision_entries};
}

// --- OutputFsync -------------------------------------------------------------

/**
 * @brief Which output files are fsync'ed before they are renamed into
 *        place (JSON `output_fsync`).
 *
 * Every output is written to a temporary in its target directory and
 * renamed only when complete, so a write error never leaves a truncated
 * file under the final name.  This knob only decides durability against
 * a crash / power cut AFTER a successful write (data on disk, then the
 * directory entry):
 *
 * - `none`: no fsync at all (scratch runs, benchmarks);
 * - `critical` (default): the small files a run is judged by --
 *   `solution.csv`, `gtopt_state.json`, the run manifest and output
 *   certificate, the final cut save -- get fsync(file) + fsync(dir);
 *   the bulk result streams do not (an fsync per stream file costs
 *   seconds on a CEN-size write-out);
 * - `all`: every output file, bulk result streams included.
 */
enum class OutputFsync : uint8_t
{
  none = 0,
  critical = 1,  ///< default
  all = 2,
};

inline constexpr auto output_fsync_entries =
    std::to_array<EnumEntry<OutputFsync>>({
        {.name = "none", .value = OutputFsync::none},
        {.name = "critical", .value = OutputFsync::critical},
        {.name = "all", .value = OutputFsync::all},
    });

[[nodiscard]] constexpr auto enum_entries(OutputFsync /*tag*/) noexcept
{
  return std::span {output_fsync_entries};
}

// --- SignalHandling: see gtopt/signal_handling.hpp (included above) ------

// --- LpScalesLevel -----------------------------------------------------------

/// Content of the `--lp-scales` sidecar written next to `--lp-file`.
enum class LpScalesLevel : std::uint8_t
{
  none = 0,  ///< No sidecar (default)
  summary = 1,  ///< Header, objective, block/stage weights, numerics
  full = 2,  ///< summary + scaled columns and row scales
};

inline constexpr auto lp_scales_level_entries =
    std::to_array<EnumEntry<LpScalesLevel>>({
        {.name = "none", .value = LpScalesLevel::none},
        {.name = "summary", .value = LpScalesLevel::summary},
        {.name = "full", .value = LpScalesLevel::full},
        {
            .name = "false",
            .value = LpScalesLevel::none,
            .is_alias = true,
        },
        {
            .name = "true",
            .value = LpScalesLevel::full,
            .is_alias = true,
        },
    });

[[nodiscard]] constexpr auto enum_entries(LpScalesLevel /*tag*/) noexcept
{
  return std::span {lp_scales_level_entries};
}

// --- BoundaryCutsValuation ---------------------------------------------------

/**
 * @brief Valuation basis for boundary (future-cost) cut coefficients and RHS.
 *
 * Determines whether the effective discount factor of the last stage
 * (combining the annual discount rate and the stage discount_factor) is
 * applied when loading boundary cuts into the LP.
 *
 * - `end_of_horizon`:  Cuts are valued at the end of the last stage.
 *                       No discount factor is applied (default).
 * - `present_value`:   Cuts are expressed in present-value terms.
 *                       The effective discount factor of the last stage
 *                       is applied to the RHS and coefficients so that
 *                       the future cost is discounted back to the
 *                       planning horizon's reference time.
 */
enum class BoundaryCutsValuation : uint8_t
{
  end_of_horizon = 0,  ///< No discounting; cuts valued at last stage (default)
  present_value = 1,  ///< Apply last-stage effective discount factor
};

inline constexpr auto boundary_cuts_valuation_entries =
    std::to_array<EnumEntry<BoundaryCutsValuation>>({
        {
            .name = "end_of_horizon",
            .value = BoundaryCutsValuation::end_of_horizon,
        },
        {
            .name = "present_value",
            .value = BoundaryCutsValuation::present_value,
        },
    });

[[nodiscard]] constexpr auto enum_entries(
    BoundaryCutsValuation /*tag*/) noexcept
{
  return std::span {boundary_cuts_valuation_entries};
}

// --- ProbabilityRescaleMode --------------------------------------------------

/**
 * @brief Controls when scenario/scene probabilities are rescaled to sum 1.0.
 *
 * Scenario `probability_factor` values should sum to 1.0 over all scenes.
 * When they do not, a warning is always emitted.  This option controls
 * whether (and when) the solver normalizes the values automatically.
 *
 * - `none`:     No rescaling.  Warn about mismatched probabilities but
 *               leave values unchanged.  This may produce incorrect
 *               expected-cost computations if probabilities do not sum
 *               to 1.0.
 * - `build`:    Rescale at build time (during validation, before LP
 *               construction).  Scenario factors are GLOBAL
 *               probabilities (a scene's weight is the sum of its
 *               scenarios' factors).  Rules, always reported as
 *               warnings (never errors):
 *               1. total ~ 1.0: left untouched (scene weights kept);
 *               2. every scene sums to ~1.0 (two or more scenes; a
 *                  single-scenario scene qualifies with factor 1.0): the
 *                  input is read as CONDITIONAL per-scene probabilities
 *                  and every factor is divided by the number of scenes,
 *                  so the scenes get equal weight;
 *               3. any other total: every factor is divided by the
 *                  global total, preserving the relative scene weights
 *                  (single-scenario scenes keep their factor as their
 *                  relative weight).  This scales the expected OPEX
 *                  relative to CAPEX; when the total is outside
 *                  [0.5, 2] the warning suggests the values are
 *                  representative-period weights (e.g. day counts),
 *                  which belong in block/stage durations instead.
 * - `runtime`:  Rescale at build time AND at runtime.  In addition to
 *               build-time normalization, scene weights are re-normalized
 *               during SDDP when a scene becomes infeasible, so the
 *               remaining feasible scenes' probabilities still sum to 1.0.
 *               This is the default.
 */
enum class ProbabilityRescaleMode : uint8_t
{
  none = 0,  ///< No rescaling, warn only
  build = 1,  ///< Rescale at build/validation time
  runtime = 2,  ///< Rescale at build time and at runtime (default)
};

inline constexpr auto probability_rescale_mode_entries =
    std::to_array<EnumEntry<ProbabilityRescaleMode>>({
        {.name = "none", .value = ProbabilityRescaleMode::none},
        {.name = "build", .value = ProbabilityRescaleMode::build},
        {.name = "runtime", .value = ProbabilityRescaleMode::runtime},
    });

[[nodiscard]] constexpr auto enum_entries(
    ProbabilityRescaleMode /*tag*/) noexcept
{
  return std::span {probability_rescale_mode_entries};
}

// --- KappaWarningMode -------------------------------------------------------

/**
 * @brief Controls warnings when the LP condition number (kappa) exceeds a
 * threshold.
 *
 * After each LP solve (forward, backward, aperture, and monolithic), the
 * solver checks the basis condition number.  When kappa exceeds
 * `kappa_threshold` (default 1e9), this option controls the response.
 *
 * - `none`:     No kappa checking or warnings.
 * - `warn`:     Log a warning with scene, phase, and iteration (default).
 * - `save_lp`:  Log a warning AND save the culprit LP file for debugging.
 * - `diagnose`: Like `save_lp`, but also analyze cut rows to identify
 *               which Benders cuts have the worst coefficient ratios.
 */
enum class KappaWarningMode : uint8_t
{
  none = 0,  ///< No kappa checking
  warn = 1,  ///< Log a warning when kappa exceeds threshold (default)
  save_lp = 2,  ///< Warn and save the LP file
  diagnose = 3,  ///< Warn, save LP, and analyze cut coefficient ranges
};

inline constexpr auto kappa_warning_mode_entries =
    std::to_array<EnumEntry<KappaWarningMode>>({
        {.name = "none", .value = KappaWarningMode::none},
        {.name = "warn", .value = KappaWarningMode::warn},
        {.name = "save_lp", .value = KappaWarningMode::save_lp},
        {.name = "diagnose", .value = KappaWarningMode::diagnose},
    });

[[nodiscard]] constexpr auto enum_entries(KappaWarningMode /*tag*/) noexcept
{
  return std::span {kappa_warning_mode_entries};
}

// --- ConstraintMode ----------------------------------------------------------

/**
 * @brief Controls error handling and verbosity for user constraint resolution.
 *
 * During LP construction, user constraint expressions reference LP columns
 * (variables), data parameters, and named user parameters.  When a reference
 * cannot be resolved (unknown element, attribute, or parameter name), this
 * option controls whether the solver logs a warning and skips the term
 * or raises a fatal error.
 *
 * - `normal`:  Log warnings for unresolved references and skip the affected
 *              terms.  Suitable for development and exploratory modeling.
 * - `strict`:  Treat any unresolved reference as a fatal error (default).
 *              Ensures no constraint terms are silently dropped.
 * - `debug`:   Like `strict`, but additionally logs detailed info about
 *              every resolved variable, parameter, and constraint row
 *              added to the LP.  Useful for verifying constraint assembly.
 */
enum class ConstraintMode : uint8_t
{
  normal = 0,  ///< Warn and skip unresolved references
  strict = 1,  ///< Fail on any unresolved reference (default)
  debug = 2,  ///< Strict + verbose logging of every resolved term
};

inline constexpr auto constraint_mode_entries =
    std::to_array<EnumEntry<ConstraintMode>>({
        {.name = "normal", .value = ConstraintMode::normal},
        {.name = "strict", .value = ConstraintMode::strict},
        {.name = "debug", .value = ConstraintMode::debug},
    });

[[nodiscard]] constexpr auto enum_entries(ConstraintMode /*tag*/) noexcept
{
  return std::span {constraint_mode_entries};
}

// --- PrevStageLink ----------------------------------------------------------

/**
 * @brief What a user-constraint ``<attr>_prev`` term reads at the FIRST
 *        block of a stage whose predecessor stage is in the SAME phase.
 *
 * Inside a chronological stage ``x_prev`` is ``x`` at the previous block.
 * At the first block of a stage the previous block belongs to the
 * previous stage:
 *
 * - `stage` (default): when that stage is in the same phase (same LP)
 *   and chronological, ``x_prev`` is ``x`` at its LAST block — ramp rows
 *   stay continuous across stage boundaries.
 * - `none`: the legacy behaviour — ``x_prev`` is the constant 0 at the
 *   first block of every stage except the horizon start.
 * - `period`: like `stage`, except on a PERIODIC stage (`Stage.periodic`,
 *   a typical day / week repeated in a cycle, ≥ 2 blocks) the first
 *   block wraps to the LAST block of the same stage (the period repeats).
 * - `phase`: like `stage`, and at the first block of a LATER phase
 *   ``x_prev`` chains across the phase boundary: it resolves to a
 *   cross-phase INCOMING column pinned (monolithic / cascade / SDDP
 *   forward pass) to the previous phase's terminal value of ``x`` —
 *   the same state-link machinery `block_state` decision variables and
 *   reservoir volumes already ride.  The producing column is the
 *   LAST block with a column at the previous phase's last stage.
 *
 * Independent of this option: the first block of the HORIZON reads the
 * element's ``initial_<attr>`` (``Generator.initial_generation``).
 * With `stage` / `none` / `period` the first block of a LATER phase has
 * no previous value (no cross-phase state): a row with an ``x_prev`` term
 * is not emitted there, so the boundary is free.
 * JSON / CLI: ``model_options.prev_stage_link``.
 */
enum class PrevStageLink : uint8_t
{
  none = 0,  ///< 0 at every stage start (legacy)
  stage = 1,  ///< previous stage's last block, same phase (default)
  period = 2,  ///< periodic stage: own last block; else as `stage`
  phase = 3,  ///< `stage` + cross-phase chain via an incoming state column
};

inline constexpr auto prev_stage_link_entries =
    std::to_array<EnumEntry<PrevStageLink>>({
        {.name = "none", .value = PrevStageLink::none},
        {.name = "stage", .value = PrevStageLink::stage},
        {.name = "period", .value = PrevStageLink::period},
        {.name = "phase", .value = PrevStageLink::phase},
    });

[[nodiscard]] constexpr auto enum_entries(PrevStageLink /*tag*/) noexcept
{
  return std::span {prev_stage_link_entries};
}

// --- OutputFlags ------------------------------------------------------------

/**
 * @brief Bitmask controlling which fields the output writer emits.
 *
 * Each `OutputContext` add-field call is gated by one of these bits:
 * - `solution`    → primal column values (suffix `sol`)
 * - `dual`        → row dual values / marginals (suffix `dual`)
 * - `reduced_cost`→ column reduced costs (suffix `cost`)
 *
 * The default when the option is unset is `all` — today's behaviour.
 * `none` disables output-field emission entirely (still creates the
 * output directory and writes the merged planning JSON).
 *
 * Combinations are expressed as comma-separated names on the CLI/JSON,
 * e.g. `--write-out solution,dual` or `"write_out": "sol,dual"`.
 * Parsing is case-insensitive and accepts the abbreviations declared in
 * @ref output_flags_entries (`sol`, `rcost`, `rc`, `cost`).
 */
enum class OutputFlags : uint8_t
{
  none = 0U,
  solution = 1U,
  dual = 2U,
  reduced_cost = 4U,
  /// Opt-in atom for streams that no current consumer reads but
  /// that may be useful for future audits / debugging.  Today this
  /// gates Generator's `capacity_dual`, `heat_rate_slack_sol/cost`,
  /// `vom_cost_sol`, `fuel_cost_sol`; and Line's piecewise-segment
  /// `flowp/flown` slices, consolidated `loss_sol`,
  /// `overloadp/overloadn_sol/cost`.  Default `write_out` is
  /// `solution | dual | reduced_cost` (extras excluded); pass
  /// `--write-out all` or `--write-out sol,dual,rc,extras` to opt
  /// in.
  extras = 8U,
  all = 15U,  // solution | dual | reduced_cost | extras
};

[[nodiscard]] constexpr auto operator|(OutputFlags a, OutputFlags b) noexcept
    -> OutputFlags
{
  return static_cast<OutputFlags>(static_cast<uint8_t>(a)
                                  | static_cast<uint8_t>(b));
}

[[nodiscard]] constexpr auto operator&(OutputFlags a, OutputFlags b) noexcept
    -> OutputFlags
{
  return static_cast<OutputFlags>(static_cast<uint8_t>(a)
                                  & static_cast<uint8_t>(b));
}

constexpr auto operator|=(OutputFlags& a, OutputFlags b) noexcept
    -> OutputFlags&
{
  a = a | b;
  return a;
}

[[nodiscard]] constexpr auto has_flag(OutputFlags set, OutputFlags bit) noexcept
    -> bool
{
  return (set & bit) != OutputFlags::none;
}

/// Named-enum table for the *atomic* flag values plus common abbreviations.
/// `all` and `none` are shortcuts also accepted by the parser.
inline constexpr auto output_flags_entries =
    std::to_array<EnumEntry<OutputFlags>>({
        {.name = "none", .value = OutputFlags::none},
        {.name = "solution", .value = OutputFlags::solution},
        {.name = "sol", .value = OutputFlags::solution, .is_alias = true},
        {.name = "dual", .value = OutputFlags::dual},
        {.name = "reduced_cost", .value = OutputFlags::reduced_cost},
        {
            .name = "reduced-cost",
            .value = OutputFlags::reduced_cost,
            .is_alias = true,
        },
        {.name = "rcost", .value = OutputFlags::reduced_cost, .is_alias = true},
        {.name = "rc", .value = OutputFlags::reduced_cost, .is_alias = true},
        {.name = "cost", .value = OutputFlags::reduced_cost, .is_alias = true},
        {.name = "extras", .value = OutputFlags::extras},
        {.name = "extra", .value = OutputFlags::extras, .is_alias = true},
        {.name = "all", .value = OutputFlags::all},
    });

[[nodiscard]] constexpr auto enum_entries(OutputFlags /*tag*/) noexcept
{
  return std::span {output_flags_entries};
}

/// Parse a comma/whitespace-separated specification into an `OutputFlags`
/// bitmask.  Empty input yields `OutputFlags::none`; unknown tokens throw
/// `std::invalid_argument` with the list of accepted names.
///
/// Accepted atoms (case-insensitive): `none`, `solution` (`sol`),
/// `dual`, `reduced_cost` (`reduced-cost`, `rcost`, `rc`, `cost`), `all`.
///
/// Examples:
///   - `"all"`           → solution | dual | reduced_cost
///   - `"sol,dual"`      → solution | dual
///   - `"none"`          → no bits set
[[nodiscard]] inline auto parse_output_flags(std::string_view spec)
    -> OutputFlags
{
  OutputFlags out {OutputFlags::none};
  std::size_t pos = 0;
  while (pos < spec.size()) {
    // Skip separators (comma, pipe, whitespace).
    while (pos < spec.size()
           && (spec[pos] == ',' || spec[pos] == '|' || spec[pos] == ' '
               || spec[pos] == '\t'))
    {
      ++pos;
    }
    const auto start = pos;
    while (pos < spec.size() && spec[pos] != ',' && spec[pos] != '|'
           && spec[pos] != ' ' && spec[pos] != '\t')
    {
      ++pos;
    }
    if (start == pos) {
      break;
    }
    const auto tok = spec.substr(start, pos - start);
    out |= require_enum<OutputFlags>("output_flags", tok);
  }
  return out;
}

/// Render an `OutputFlags` bitmask back into its canonical comma-separated
/// form (for logging / JSON round-trip).  `all` and `none` are emitted as
/// themselves; any other combination lists the atomic bits in enum order.
[[nodiscard]] inline auto output_flags_to_string(OutputFlags flags)
    -> std::string
{
  if (flags == OutputFlags::none) {
    return "none";
  }
  if (flags == OutputFlags::all) {
    return "all";
  }
  std::string out;
  const auto append = [&](std::string_view name)
  {
    if (!out.empty()) {
      out += ',';
    }
    out += name;
  };
  if (has_flag(flags, OutputFlags::solution)) {
    append("solution");
  }
  if (has_flag(flags, OutputFlags::dual)) {
    append("dual");
  }
  if (has_flag(flags, OutputFlags::reduced_cost)) {
    append("reduced_cost");
  }
  return out;
}

/// Per-atom class-name allow-list layered on top of an `OutputFlags`
/// bitmask.  An empty list for an atom means "no restriction — apply
/// to every element class"; a non-empty list restricts that atom to
/// the listed class `cname`s (`Generator`, `Bus`, `Line`, `Battery`,
/// `Reservoir`, `Junction`, `Demand`, …, matching the strings each
/// `*LP` class passes as the first argument to `add_col_sol` /
/// `add_col_cost` / `add_row_dual`).
///
/// Syntax accepted by `parse_output_selection`:
///
///   - `sol,dual,rc`                       → all atoms, no scope
///   - `sol,dual,rc:Generator,Line`        → rc only on Generator & Line
///   - `sol:Generator,Line,dual:Bus,rc`    → mixed per-atom scopes
///   - `all`                               → all atoms, no scope
///   - `none`                              → no atoms
///
/// Class names appearing after a colon (or as bare tokens following a
/// scoped atom) extend the *previous* atom's allow-list — that's how
/// `sol,dual,rc:Generator,Line` parses (Generator + Line both belong
/// to rc, not as new atoms).
struct OutputSelection
{
  OutputFlags atoms {OutputFlags::none};
  std::vector<std::string> sol_classes {};
  std::vector<std::string> dual_classes {};
  std::vector<std::string> rc_classes {};
  std::vector<std::string> extra_classes {};

  /// Construct with no atoms and no scope — matches a default
  /// `OutputFlags::none`.
  constexpr OutputSelection() noexcept = default;

  /// Construct from a bare `OutputFlags` (no per-atom scope).  Used by
  /// the compiled defaults and by tests that still think in terms of
  /// the legacy bitmask only.
  /* implicit */ constexpr OutputSelection(OutputFlags f) noexcept
      : atoms {f}
  {
  }

  /// True if the given atom is enabled AND, if a class scope is set
  /// for that atom, `cname` appears in the allow-list.  Empty scope =
  /// applies to every class.
  [[nodiscard]] auto emits(OutputFlags atom,
                           std::string_view cname) const noexcept -> bool
  {
    if (!has_flag(atoms, atom)) {
      return false;
    }
    const auto& list = scope_const(atom);
    if (list.empty()) {
      return true;
    }
    for (const auto& allowed : list) {
      if (allowed == cname) {
        return true;
      }
    }
    return false;
  }

  /// Mutable accessor for the per-atom scope vector, used by the parser
  /// to append class names.  Returns a reference to the vector for
  /// the *single* atom bit; for aliases like `all` that expand to
  /// multiple atoms, the caller distributes scope entries by walking
  /// the individual bits.
  [[nodiscard]] auto scope_mut(OutputFlags atom) noexcept
      -> std::vector<std::string>&
  {
    switch (atom) {
      case OutputFlags::solution:
        return sol_classes;
      case OutputFlags::dual:
        return dual_classes;
      case OutputFlags::reduced_cost:
        return rc_classes;
      case OutputFlags::extras:
        return extra_classes;
      default:
        // Aliases (`all`, `none`) and unknown bits never hit this path
        // — the parser breaks them into atom-bit components first.
        return rc_classes;
    }
  }

  [[nodiscard]] auto scope_const(OutputFlags atom) const noexcept
      -> const std::vector<std::string>&
  {
    switch (atom) {
      case OutputFlags::solution:
        return sol_classes;
      case OutputFlags::dual:
        return dual_classes;
      case OutputFlags::reduced_cost:
        return rc_classes;
      case OutputFlags::extras:
        return extra_classes;
      default:
        return rc_classes;
    }
  }

  [[nodiscard]] auto operator==(const OutputSelection&) const noexcept
      -> bool = default;
};

/// Parse `OutputSelection` from a comma-separated specification.  See
/// `OutputSelection`'s docstring for the full syntax.
///
/// Throws `std::invalid_argument` on:
///   - unknown atom keyword (with a list of accepted names),
///   - a class-name continuation that has no preceding atom (e.g.
///     `Generator,sol` would error because `Generator` precedes any
///     scoped atom).
[[nodiscard]] inline auto parse_output_selection(std::string_view spec)
    -> OutputSelection
{
  OutputSelection out;
  // Track which atom bit(s) are currently accepting class-name
  // continuations.  `solution | dual | reduced_cost` for aliases like
  // `all` — class names following such an alias extend every atom's
  // scope.  Zero (== OutputFlags::none) means "no scope context", so
  // a bare class-name token without a preceding atom is an error.
  OutputFlags scope_target = OutputFlags::none;

  const auto distribute_scope = [&](OutputFlags target, std::string_view cls)
  {
    if (has_flag(target, OutputFlags::solution)) {
      out.sol_classes.emplace_back(cls);
    }
    if (has_flag(target, OutputFlags::dual)) {
      out.dual_classes.emplace_back(cls);
    }
    if (has_flag(target, OutputFlags::reduced_cost)) {
      out.rc_classes.emplace_back(cls);
    }
  };

  const auto is_sep = [](char c)
  { return c == ',' || c == '|' || c == ' ' || c == '\t'; };

  std::size_t pos = 0;
  while (pos < spec.size()) {
    while (pos < spec.size() && is_sep(spec[pos])) {
      ++pos;
    }
    const auto start = pos;
    while (pos < spec.size() && !is_sep(spec[pos])) {
      ++pos;
    }
    if (start == pos) {
      break;
    }
    const auto tok = spec.substr(start, pos - start);
    const auto colon = tok.find(':');
    const auto atom_part =
        (colon == std::string_view::npos) ? tok : tok.substr(0, colon);
    const auto inline_class = (colon == std::string_view::npos)
        ? std::string_view {}
        : tok.substr(colon + 1);

    // Try parsing the leading word as an atom name (or alias).  We
    // tolerate `all`/`none` which expand to multi-bit atom sets — the
    // distribute_scope helper handles either case.
    auto atom_opt = enum_from_name<OutputFlags>(atom_part);
    if (atom_opt) {
      out.atoms |= *atom_opt;
      scope_target = *atom_opt;
      if (!inline_class.empty()) {
        distribute_scope(scope_target, inline_class);
      }
      continue;
    }

    // Not an atom — must be a class-name continuation of the most
    // recent scoped atom.
    if (scope_target == OutputFlags::none) {
      throw std::invalid_argument(std::format(
          "output_flags: unknown atom '{}' (or class-name continuation "
          "with no preceding scoped atom)",
          tok));
    }
    distribute_scope(scope_target, tok);
  }
  return out;
}

/// Render an `OutputSelection` back into its canonical
/// comma-separated form (round-trip with `parse_output_selection`).
[[nodiscard]] inline auto output_selection_to_string(const OutputSelection& sel)
    -> std::string
{
  if (sel.atoms == OutputFlags::none) {
    return "none";
  }
  const auto append_atom = [&](std::string& out,
                               std::string_view name,
                               const std::vector<std::string>& scope)
  {
    if (!out.empty()) {
      out += ',';
    }
    out += name;
    for (std::size_t i = 0; i < scope.size(); ++i) {
      out += (i == 0) ? ':' : ',';
      out += scope[i];
    }
  };

  // When all three atoms are set AND none has a per-class scope we
  // collapse to the keyword "all" for compactness.
  const auto fully_unscoped = sel.atoms == OutputFlags::all
      && sel.sol_classes.empty() && sel.dual_classes.empty()
      && sel.rc_classes.empty();
  if (fully_unscoped) {
    return "all";
  }

  std::string out;
  if (has_flag(sel.atoms, OutputFlags::solution)) {
    append_atom(out, "solution", sel.sol_classes);
  }
  if (has_flag(sel.atoms, OutputFlags::dual)) {
    append_atom(out, "dual", sel.dual_classes);
  }
  if (has_flag(sel.atoms, OutputFlags::reduced_cost)) {
    append_atom(out, "reduced_cost", sel.rc_classes);
  }
  return out;
}

}  // namespace gtopt
