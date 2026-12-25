/**
 * @file      resource_limits.hpp
 * @brief     Opt-in size limits on the input case and the assembled LPs
 * @date      2026-11-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `ResourceLimits` (JSON `options.resource_limits`) lets a service that
 * runs untrusted or user-submitted cases reject oversized input with a
 * clear error instead of exhausting memory or disk.  Every
 * limit is unset by default — unlimited, the historical behaviour — so
 * no legitimate long or large run is ever cut short unless the operator
 * asks for it.  A limit `<= 0` also means unlimited.
 *
 * The one exception is the size of a single input TEXT file (a planning
 * JSON, a `system_file`, a JSON `user_constraint_file`, a merged case, a
 * CSV): those are read into memory whole and may be stored compressed,
 * so an UNSET `max_input_file_size` does not mean "unlimited" at read
 * time — the readers cap the DECOMPRESSED content at
 * `ResourceLimits::default_max_input_file_size` (8 GiB, generous on
 * purpose: legitimate planning JSON files reach hundreds of MB; the cap
 * only stops decompression bombs, where a ~1 KB gzip expands towards 1
 * TB).  Setting `max_input_file_size` overrides the default; a value
 * `<= 0` (or beyond uint64) restores the historical unlimited
 * behaviour.  See `input_file_cap()` / `planning_input_file_cap()` and
 * the readers (`read_json_input_text`, `read_text_file`,
 * `slurp_text_file`).
 *
 * Limits:
 *  - `max_scenarios`, `max_stages`, `max_blocks`: simulation size,
 *    checked by `validate_planning` (a validation error);
 *  - `max_lp_rows`, `max_lp_cols`, `max_lp_nonzeros`: size of every
 *    (scene, phase) LP, checked right after it is assembled (the build
 *    throws `ResourceLimitError`);
 *  - `max_input_file_size` (bytes): every Parquet / CSV input data file
 *    is checked before it is read; the planning JSON files too when the
 *    limit is given on the command line
 *    (`--set resource_limits.max_input_file_size=N`), since the case
 *    options are only known after the JSON is parsed.  At READ time the
 *    text readers above apply the finite
 *    `default_max_input_file_size` when it is unset.
 *
 * Memory / CPU-time ceilings belong to the OS (`prlimit`, systemd
 * `MemoryMax=` / cgroups); see docs/security.md.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

/// Thrown when an assembled LP exceeds a `ResourceLimits` LP-size limit.
class ResourceLimitError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

#ifdef GTOPT_TEST_HOOKS
namespace detail
{
/// TEST-ONLY: when non-zero, replaces `default_max_input_file_size` in
/// `ResourceLimits::input_file_cap()` so a test can prove a reader
/// applies the default cap without writing gigabytes.
inline std::atomic<std::uint64_t> test_default_input_file_cap {0};
}  // namespace detail
#endif

struct ResourceLimits
{
  /// Default read-time cap on ONE input text file (planning JSON,
  /// `system_file`, JSON user constraint, merged case, CSV), in bytes,
  /// applied to the DECOMPRESSED content when the file is stored
  /// compressed.  Generous on purpose: legitimate planning JSON files
  /// reach hundreds of MB, and this only stops decompression bombs
  /// (a ~1 KB `.zst` can expand towards 1 TB).  Override with
  /// `max_input_file_size`; `<= 0` restores "unlimited".
  static constexpr std::uint64_t default_max_input_file_size = std::uint64_t {8}
      << 30U;  // 8 GiB

  OptInt max_scenarios {};  ///< scenario_array size
  OptInt max_stages {};  ///< stage_array size
  OptInt max_blocks {};  ///< block_array size
  OptInt max_lp_rows {};  ///< rows of one (scene, phase) LP
  OptInt max_lp_cols {};  ///< columns of one (scene, phase) LP
  OptInt max_lp_nonzeros {};  ///< matrix non-zeros of one (scene, phase) LP
  /// Size in bytes of any planning JSON / input data file.  A real so
  /// that large values (`1e10`) are easy to write in JSON.
  OptReal max_input_file_size {};

  constexpr void merge(const ResourceLimits& other) noexcept
  {
    merge_opt(max_scenarios, other.max_scenarios);
    merge_opt(max_stages, other.max_stages);
    merge_opt(max_blocks, other.max_blocks);
    merge_opt(max_lp_rows, other.max_lp_rows);
    merge_opt(max_lp_cols, other.max_lp_cols);
    merge_opt(max_lp_nonzeros, other.max_lp_nonzeros);
    merge_opt(max_input_file_size, other.max_input_file_size);
  }

  /// True when @p n is within @p limit (unset or `<= 0` = unlimited).
  [[nodiscard]] static constexpr bool within(const OptInt& limit,
                                             std::size_t n) noexcept
  {
    return !limit.has_value() || *limit <= 0
        || n <= static_cast<std::size_t>(*limit);
  }

  /// The effective file-size limit in bytes, or nullopt when unlimited.
  [[nodiscard]] constexpr std::optional<std::uint64_t>
  effective_max_input_file_size() const noexcept
  {
    if (!max_input_file_size.has_value() || !(*max_input_file_size > 0.0)) {
      return std::nullopt;
    }
    if (*max_input_file_size >= 1.8e19) {  // beyond uint64: unlimited
      return std::nullopt;
    }
    return static_cast<std::uint64_t>(*max_input_file_size);
  }

  /// The cap the text readers enforce on the (decompressed) content of
  /// one input file: `effective_max_input_file_size()` when the option is
  /// set, else the finite `default_max_input_file_size`.  Unlike
  /// `effective_max_input_file_size()`, an UNSET option yields the
  /// default (decompression-bomb protection); an explicit value `<= 0`
  /// (or beyond uint64) still means unlimited.  Pass the result to
  /// `read_json_input_text` / `read_text_file` / `slurp_text_file`
  /// (a nullopt there means "no cap").
  [[nodiscard]] std::optional<std::uint64_t> input_file_cap() const noexcept
  {
    if (!max_input_file_size.has_value()) {
#ifdef GTOPT_TEST_HOOKS
      if (const auto cap = detail::test_default_input_file_cap.load(
              std::memory_order_relaxed);
          cap != 0)
      {
        return cap;
      }
#endif
      return default_max_input_file_size;
    }
    return effective_max_input_file_size();
  }
};

/// Error message when the simulation exceeds a limit, else nullopt.
[[nodiscard]] std::optional<std::string> check_simulation_limits(
    const ResourceLimits& limits,
    std::size_t num_scenarios,
    std::size_t num_stages,
    std::size_t num_blocks);

/// Error message when an LP exceeds a limit, else nullopt.
[[nodiscard]] std::optional<std::string> check_lp_limits(
    const ResourceLimits& limits,
    std::string_view lp_name,
    std::size_t rows,
    std::size_t cols,
    std::size_t nonzeros);

/// Error message when @p path is larger than @p max_bytes (nullopt =
/// unlimited), else nullopt.  A file that cannot be sized is not an error
/// here (the reader reports a missing file itself).
[[nodiscard]] std::optional<std::string> check_input_file_size(
    const std::filesystem::path& path, std::optional<std::uint64_t> max_bytes);

/// Check every planning file of @p planning_files against the limit given
/// on the command line as `--set resource_limits.max_input_file_size=N`
/// (looked up in @p set_options; the case options are not parsed yet).
/// A planning file named without its `.json` extension is also tried with
/// it; a `.json.gz` / `.json.zst` file (named, or read in place of a
/// missing `x.json`) is checked on its DECOMPRESSED size.  Returns the
/// first error, or nullopt (also when no limit is set or
/// the value does not parse).
[[nodiscard]] std::optional<std::string> check_planning_file_sizes(
    const std::vector<std::string>& planning_files,
    const std::vector<std::string>& set_options);

/// The read-time cap of the planning JSON files of one run (the value the
/// readers pass to `read_json_input_text`): the
/// `resource_limits.max_input_file_size` given on the command line
/// (`--set`, looked up in @p set_options — the case options are not
/// parsed yet), or the finite `ResourceLimits::default_max_input_file_size`
/// when it is not given.  An explicit value `<= 0` (or beyond uint64)
/// means unlimited; a value that does not parse falls back to the default
/// (`apply_set_options` reports the bad value later).
[[nodiscard]] std::optional<std::uint64_t> planning_input_file_cap(
    const std::vector<std::string>& set_options);

}  // namespace gtopt
