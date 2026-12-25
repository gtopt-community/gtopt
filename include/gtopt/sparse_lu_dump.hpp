/**
 * @file      sparse_lu_dump.hpp
 * @brief     Opt-in dump of the matrices handed to the sparse LU
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Off by default.  With `GTOPT_LU_DUMP_DIR=<dir>` in the environment,
 * the call sites that factor a matrix (the AC power flow Newton
 * Jacobian, the PTDF reduced susceptance matrix) write it once per
 * (label, kind) as Matrix Market `coordinate real general` (1-based,
 * shortest round-trip doubles) to `<dir>/<label>_<kind>.mtx`.  The label
 * is the calling thread's `DumpLabel` (e.g. the AC check sets
 * `acpf_s<scenario>_t<stage>_b<block>_isl<k>_n<buses>` per block and
 * island, `ac_check_lu_dump_label`); a kind is dumped
 * once per label, the first matrix factored under it.
 *
 * Each dump is four files: `<key>.mtx` (scaled: exactly what the LU
 * gets), `<key>_raw.mtx` (the same matrix in the physical units of the
 * formulation, raw = Dr⁻¹·scaled·Dc⁻¹) and the diagonal scales
 * `<key>_dr.mtx` / `<key>_dc.mtx` (Matrix Market `array real general`,
 * n x 1), so that scaled = Dr·raw·Dc.  A call site without a scaling
 * passes none: both scales are 1 and raw = scaled.
 * `GTOPT_LU_DUMP_MAX` caps the number of files of a process (default
 * 64, so 16 four-file dumps); a dump that would pass the cap is not
 * written at all, never a partial one.  The real-system matrices of
 * gtopt-lu's tests come from here.
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

#include <gtopt/sparse_lu.hpp>

namespace gtopt::sparse_lu
{

/// Where and how many matrices to dump; an empty `dir` is off.
struct DumpConfig
{
  std::filesystem::path dir {};
  /// Cap on the files written (`GTOPT_LU_DUMP_MAX`), not on the dumps: a
  /// dump is four files, one in sequence mode without scales.
  std::size_t max_files {64};
  /// Sequence mode (`GTOPT_LU_DUMP_SEQ=1`): write every call, not only the
  /// first per (label, kind); files get a `_k<NNNNNN>` counter per key, and
  /// the raw / scale files only when a scale is given.  For refactor
  /// sequences (one pattern, changing values).
  bool sequence {false};
};

/// The dump configuration: `GTOPT_LU_DUMP_DIR` / `GTOPT_LU_DUMP_MAX` read
/// at the first call, unless `set_dump_config` ran before.
[[nodiscard]] DumpConfig dump_config();

/// Replace the dump configuration (tests; a host that wants dumps
/// without the environment).  Resets the per-label bookkeeping and the
/// file count.
void set_dump_config(DumpConfig cfg);

/// True when dumping is on (cheap: one atomic load after the first call).
[[nodiscard]] bool dump_enabled() noexcept;

/// Sets the calling thread's dump label for its lifetime (restores the
/// previous one).  Characters outside [A-Za-z0-9_.-] become '_'.
class DumpLabel
{
public:
  explicit DumpLabel(std::string_view label);
  ~DumpLabel();
  DumpLabel(const DumpLabel&) = delete;
  DumpLabel& operator=(const DumpLabel&) = delete;
  DumpLabel(DumpLabel&&) = delete;
  DumpLabel& operator=(DumpLabel&&) = delete;

private:
  std::string m_prev_;
};

/// The calling thread's dump label ("lu" when none is set).
[[nodiscard]] std::string current_dump_label();

/// Write @p pattern with @p values (indexed by CSC slot) as a Matrix
/// Market file; @p comment lines go after the header.  False on an I/O
/// error or a size mismatch.
[[nodiscard]] bool write_matrix_market(const std::filesystem::path& path,
                                       const Pattern& pattern,
                                       std::span<const double> values,
                                       std::string_view comment = {});

/// Write a dense vector as a Matrix Market `array real general` n x 1.
[[nodiscard]] bool write_matrix_market_vector(const std::filesystem::path& path,
                                              std::span<const double> v,
                                              std::string_view comment = {});

/// Dump hook of the factor call sites: when dumping is on, the label
/// (`current_dump_label()`) has no @p kind file yet and the cap is not
/// reached, write `<dir>/<label>_<kind>.mtx` (the scaled matrix, as the
/// LU gets it), its `_raw` twin and the `_dr` / `_dc` scales.
/// @p row_scale / @p col_scale: Dr and Dc of scaled = Dr·raw·Dc (empty:
/// ones; else n entries, nonzero).  Returns the path of the scaled
/// matrix, empty when nothing was written.  Never throws; the first I/O
/// error of the process (directory or file, sequence mode included) is
/// logged once, with the file layer's message.
std::filesystem::path dump_matrix(
    const Pattern& pattern,
    std::span<const double> values,
    std::string_view kind,
    std::span<const double> row_scale = {},
    std::span<const double> col_scale = {}) noexcept;

}  // namespace gtopt::sparse_lu
