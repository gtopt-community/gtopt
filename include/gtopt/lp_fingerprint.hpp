/**
 * @file      lp_fingerprint.hpp
 * @brief     LP structural fingerprint for formulation integrity verification
 * @date      Mon Apr  7 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides a structural "fingerprint" of an LP formulation that captures
 * which types of variables and constraints exist (class, name, context type)
 * without depending on element counts.  Two systems with 100 generators or
 * 20 generators produce the same structural template.
 *
 * The fingerprint has two sections:
 * - **structural**: sorted, deduplicated template entries + SHA-256 hash
 *   (used for regression comparison)
 * - **stats**: per-class column/row counts (informational only)
 */

#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/lp_context.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/stable_vector.hpp>

namespace gtopt
{

/// A single entry in the structural template: identifies one type of
/// LP column or row by its class, variable/constraint name, and context
/// granularity level.
struct FingerprintEntry
{
  std::string class_name;
  std::string
      variable_name;  ///< variable_name (cols) or constraint_name (rows)
  std::string context_type;  ///< "StageContext", "BlockContext", etc.

  auto operator<=>(const FingerprintEntry&) const = default;
};

/// Per-class column/row count statistics (informational, not compared).
struct FingerprintStats
{
  size_t total_cols {};
  size_t total_rows {};
  std::map<std::string, size_t> cols_by_class;
  std::map<std::string, size_t> rows_by_class;
};

/// Merkle digest of the values (bounds, costs, coefficients, RHS) of one
/// element `(class, uid)`: SHA-256 over its columns and rows in build
/// order, each keyed by its LP label (`class_variable_uid_ctx...`), with
/// the coefficients of a row sorted by the label of their column.
/// `exact` hashes the IEEE-754 bit patterns, `rounded` the values printed
/// with 12 significant digits (insensitive to last-bit noise).
struct FingerprintElementDigest
{
  Uid uid {unknown_uid};
  std::size_t cols {0};
  std::size_t rows {0};
  std::string exact;
  std::string rounded;
};

/// Per-class Merkle node: SHA-256 over the `uid:digest\n` lines of its
/// elements (uid ascending), for both variants.
struct FingerprintClassDigest
{
  std::string class_name;
  std::string exact;
  std::string rounded;
  std::vector<FingerprintElementDigest> elements;
};

/// Nonzero count of one (row class, column class) pair.
struct FingerprintIncidence
{
  std::string row_class;
  std::string col_class;
  std::size_t nnz {0};

  auto operator<=>(const FingerprintIncidence&) const = default;
};

/// Complete LP fingerprint for one LP phase.
struct LpFingerprint
{
  /// Depth computed (see IntegrityOptions::fingerprint_level); the JSON
  /// file is version 1 for level 1 and version 2 above.
  int level {1};

  // ── Structural (used for comparison) ────────────────────────────────────
  std::vector<FingerprintEntry> col_template;  ///< sorted, unique
  std::vector<FingerprintEntry> row_template;  ///< sorted, unique
  size_t untracked_cols {};  ///< cols with empty class_name or monostate ctx
  size_t untracked_rows {};  ///< rows with empty class_name or monostate ctx
  std::string col_hash;  ///< SHA-256 of col_template
  std::string row_hash;  ///< SHA-256 of row_template
  std::string structural_hash;  ///< SHA-256 of col_hash + row_hash

  // ── Stats (informational only) ──────────────────────────────────────────
  FingerprintStats stats;

  // ── Level 2: incidence + value Merkle tree ──────────────────────────────
  std::vector<FingerprintIncidence> incidence;  ///< sorted
  std::vector<FingerprintClassDigest> value_classes;  ///< by class name
  std::string values_exact;  ///< root: SHA-256 of `class:digest\n` lines
  std::string values_rounded;

  // ── Level 3: exact hash of the flat LP handed to the solver ─────────────
  std::string flat_hash;
  std::size_t flat_nnz {0};
};

struct FlatLinearProblem;

/// Level-3 digest: SHA-256 over the flat LP exactly as loaded into the
/// solver (dimensions, column-major matrix, bounds, objective, integer
/// columns, scale factors and objective scale), raw little-endian bytes.
[[nodiscard]] std::string flat_lp_hash(const FlatLinearProblem& flat);

/// Compact JSON object of the cell's hashes, for the run manifest.
[[nodiscard]] std::string fingerprint_summary_json(const LpFingerprint& fp);

// sha256_hex() (FIPS 180-4) lives in <gtopt/sha256.hpp>, included below
// for the callers that used it from here.

/// Map an LpContext variant to its human-readable type name.
/// Returns "monostate" for context-free entries.
[[nodiscard]] auto context_type_name(const LpContext& context)
    -> std::string_view;

/// Compute the LP fingerprint from raw LP columns and rows.
/// @param cols  Vector of SparseCol (from LinearProblem)
/// @param rows  Vector of SparseRow (from LinearProblem)
/// @param level 1 = structural template only (default); >= 2 also
///              computes the incidence and the value Merkle tree.
[[nodiscard]] auto compute_lp_fingerprint(const std::vector<SparseCol>& cols,
                                          const std::vector<SparseRow>& rows,
                                          int level = 1) -> LpFingerprint;

/// Same, from `LinearProblem`'s stable row / column storage.
[[nodiscard]] auto compute_lp_fingerprint(const StableVector<SparseCol>& cols,
                                          const StableVector<SparseRow>& rows,
                                          int level = 1) -> LpFingerprint;

/// Write an LP fingerprint to a JSON file.
/// @param fingerprint  The fingerprint to serialize
/// @param filepath     Output file path (will be created/overwritten)
/// @param scene_uid    Scene UID for the JSON metadata
/// @param phase_uid    Phase UID for the JSON metadata
void write_lp_fingerprint(const LpFingerprint& fingerprint,
                          const std::string& filepath,
                          int scene_uid = 0,
                          int phase_uid = 0);

}  // namespace gtopt
