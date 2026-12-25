/**
 * @file      sddp_cut_transfer.hpp
 * @brief     Cut transfer between LPs with different state spaces:
 *            fingerprints, state maps and the coefficient transform
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A saved Benders cut is a row over state keys `(class, var, uid)`:
 *
 *     α + Σ_k b_k · x_prev[k] ≥ a
 *
 * Loading it into another LP (a cascade level, a hot start) needs every
 * key to name the same state in the target.  This header holds the
 * pieces that make that explicit:
 *
 * - `CutFingerprint`: written into the cut file's metadata — the element
 *   name behind every state key, the scene and phase layout, the cut
 *   space and `scale_objective`.  On load a resolved uid whose element
 *   has a different name (a reused uid) is detected, never silent.
 * - `StateMap`: a linear map `x_prev[from] = Σ_j M_j · x_next[to_j]`
 *   per transition (aggregated corridors, split candidates, merged
 *   storages).  Substituting it gives `α + Σ_j (Mᵀb)_j x_next[j] ≥ a`;
 *   the right-hand side is unchanged.
 * - `transform_cut_coefficients`: resolves every coefficient by uid,
 *   then by element name, then through the map, and counts each path.
 *
 * Validity of a mapped cut (it must stay a lower bound of the target's
 * cost-to-go `V_next`): the source cut bounds `V_prev`, so the mapped
 * cut is valid when `V_prev(M·x) ≤ V_next(x)` for every target state x.
 * - identity (same element, same var): exact when both levels model the
 *   element the same way, and valid when the source level is a
 *   relaxation of the target (lossless / transport / LP relaxation /
 *   pruned network -> full network).
 * - sum (`x_coarse = Σ x_fine`, a reduced corridor or a merged storage):
 *   valid when the coarse level is a relaxation of the fine one for the
 *   summed state (a corridor of summed capacity can carry every flow the
 *   fine lines can).  Not guaranteed when the coarse level imposes a
 *   physics the fine one does not (an equivalent-reactance DC corridor).
 * - split (one coarse candidate -> several fine candidates) and any
 *   other coefficient: valid only under the same relaxation condition;
 *   gtopt cannot check it, so mapped coefficients are counted and
 *   reported separately.
 * Cuts never transfer validly from a finer level to a relaxation of it
 * (the reverse direction): the cut may cut off the relaxation's optimum.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/error.hpp>
#include <gtopt/iteration.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

struct CutKey;  // sddp_cut_store.hpp

/// `Error::status` of a cut load refused because the cuts would be
/// wrong in the target (a reused uid, a corrupt or non-physical cut
/// file, unresolved keys in `error` mode).  A cascade never continues
/// past such a load.
inline constexpr int cut_transfer_refused_status = 1;

/// Cut-file metadata key holding `CutFingerprint::encode()`.
inline constexpr std::string_view cut_fingerprint_meta_key =
    "gtopt_fingerprint";

/// A state key `(class, var, uid)` as stored in a cut file.
struct StateKey
{
  std::string cls {};
  std::string var {};
  Uid uid {unknown_uid};

  [[nodiscard]] auto operator<=>(const StateKey&) const = default;

  /// `"class:var:uid"`.
  [[nodiscard]] auto label() const -> std::string;
};

/// One term of a state-map row: `coeff · x_next[to]`.
struct StateMapTerm
{
  StateKey to {};
  double coeff {1.0};
};

/// Linear map from a source LP's state keys to a target LP's:
/// `x_prev[from] = Σ coeff · x_next[to]`.  A row whose `from.var` is
/// `"*"` applies to every var of that `(class, uid)` and maps it onto
/// the same var of each `to` key (whose var must then also be `"*"`).
class StateMap
{
public:
  static constexpr std::string_view any_var = "*";

  void add(StateKey from, StateKey to, double coeff);

  /// Terms of the row for @p from (exact var first, then the `"*"`
  /// row of its `(class, uid)` with the var substituted).  Empty when
  /// no row maps the key.
  [[nodiscard]] auto find(const StateKey& from) const
      -> std::vector<StateMapTerm>;

  [[nodiscard]] auto empty() const noexcept -> bool { return m_rows_.empty(); }
  [[nodiscard]] auto size() const noexcept -> std::size_t
  {
    return m_rows_.size();
  }

private:
  std::map<StateKey, std::vector<StateMapTerm>> m_rows_ {};
};

/// Parse a state-map CSV:
/// `from_class,from_var,from_uid,to_class,to_var,to_uid,coeff`
/// (header line naming these columns required, any order; `#` comment
/// lines and blank lines ignored).  The CSV is read by `arrow::csv`
/// (quoted names with commas / quotes allowed); a row whose field count
/// differs from the header's, or an empty / non-numeric uid or coeff, is
/// an error.
[[nodiscard]] auto parse_state_map_csv(std::string_view text,
                                       std::string_view origin)
    -> std::expected<StateMap, Error>;

/// Read and parse a state-map CSV file (see `parse_state_map_csv`),
/// through the path sandbox's read check.
[[nodiscard]] auto load_state_map_csv(const std::string& path)
    -> std::expected<StateMap, Error>;

/// What a cut file says about the LP it was written from.
struct CutFingerprint
{
  /// Coefficients and rhs are physical ($ and physical state units):
  /// independent of `scale_objective` and of the column scales.
  static constexpr std::string_view physical_space = "physical";

  std::string cut_space {physical_space};
  double scale_objective {1.0};
  /// `CutSharingMode` name of the writer (`"none"`, `"multicut"`, …).
  std::string sharing_mode {};
  /// Scene uids in scene-index order (the multicut α column of scene
  /// index i has uid `sddp_alpha_uid + i`).
  std::vector<Uid> scene_uids {};
  /// Phase uids in phase-index order.
  std::vector<Uid> phase_uids {};
  /// Element name behind each `(class, uid)` state key.
  std::map<std::pair<std::string, Uid>, std::string> names {};

  [[nodiscard]] auto encode() const -> std::string;
  [[nodiscard]] static auto decode(std::string_view text)
      -> std::expected<CutFingerprint, std::string>;

  /// Recorded element name of `(cls, uid)`, empty when unknown.
  [[nodiscard]] auto name_of(std::string_view cls, Uid uid) const
      -> std::string_view;
};

/// How a cut load treats its coefficients (see `CascadeTransition`).
struct CutLoadOptions
{
  CutMissingKeyMode missing_key_mode {CutMissingKeyMode::drop};
  CutKeyMatchMode key_match {CutKeyMatchMode::uid_or_name};
  CutKeyMismatchMode key_mismatch {CutKeyMismatchMode::error};
  /// Explicit state map of the transition (not owned; may be null).
  const StateMap* state_map {nullptr};
  /// Lost-cut fraction above which the load logs at ERROR level.
  double max_lost_fraction {0.10};
  /// Added to every loaded cut's iteration index.  A second file loaded
  /// into an LP that already holds cuts (a cascade level's own
  /// `cuts_input_file` after its inherited cuts) passes the solver's
  /// current iteration offset, so its cuts get new `CutKey`s / row
  /// labels instead of colliding with the cuts already installed.
  IterationIndex iteration_shift {};
  /// Rows whose (shifted) `CutKey` is in this set are not installed and
  /// are counted in `CutLoadResult::duplicates_skipped` (not lost).  The
  /// cascade passes the keys its level hot start already installed from
  /// the same file, so cuts inherited from a previous level that loaded
  /// that file are not installed twice.  Not owned; may be null.
  const std::set<CutKey>* skip_keys {nullptr};
  /// When set, receives the (shifted) `CutKey` of every row the load
  /// read: installed, lost, or skipped through `skip_keys`.  May point
  /// at the same set as `skip_keys`: loading several files into one LP
  /// then installs each cut once, whatever file holds it.  Not owned;
  /// may be null.
  std::set<CutKey>* read_keys_out {nullptr};
  /// Install (and store) every per-scene row on EVERY scene of the
  /// target, not only on its origin scene.  The cascade sets it when the
  /// previous level ran a single representative scene
  /// (`CascadeLevelMethod::forward_scenes`): its cuts were built on the
  /// one scene, and the next level needs them on all of its scenes.  The
  /// copies differ only by destination scene (origin-encoded `extra`),
  /// so their keys and row labels never collide.  The source scene had
  /// probability 1 (the single active scene is renormalised), so each
  /// copy is rescaled to its destination scene's probability p_d: the
  /// rhs and every coefficient except the future-cost (α) one times p_d.
  bool broadcast_to_all_scenes {false};
};

/// LP-side lookups of a load (callbacks, so the transform can be unit
/// tested without an LP).
struct CutKeyResolver
{
  /// Phase-state column of a key in the target LP.
  std::function<std::optional<int>(const StateKey&)> find_col {};
  /// Current element name of `(cls, uid)` (empty when unknown).
  std::function<std::string(std::string_view, Uid)> name_of {};
  /// Current uid of the element named `name` in class `cls`.
  std::function<std::optional<Uid>(std::string_view, std::string_view)>
      uid_of {};
  /// Remap of a multicut α uid by scene uid (null = keep the uid);
  /// `nullopt` = the α's scene does not exist in the target.
  std::function<std::optional<Uid>(Uid)> remap_alpha {};
};

/// Per-cut result of `transform_cut_coefficients`.
struct TransformedCut
{
  /// Target columns and their (summed) coefficients.
  std::vector<std::pair<int, double>> cols {};
  int total {};  ///< Non-zero coefficients read
  int identity {};  ///< Resolved by uid (same element)
  int by_name {};  ///< Resolved by element name (uid changed)
  int mapped {};  ///< Resolved through the state map
  int unmapped {};  ///< Not resolved
  int mismatched {};  ///< uid resolved to an element of another name
  int alpha_remapped {};  ///< α uid re-routed by scene uid
  std::vector<std::string> unmapped_keys {};
  std::vector<std::string> mismatch_keys {};
};

/// Resolve one cut's coefficients into the target LP: by uid (checking
/// the recorded name when a fingerprint exists), then by name (when
/// `key_match = uid_or_name`), then through `opts.state_map` (every
/// term must resolve).  A uid that resolves to an element with another
/// name is a mismatch: with `key_mismatch = warn` it is re-resolved by
/// name, with `error` it is counted and the caller fails the load.
[[nodiscard]] auto transform_cut_coefficients(
    std::span<const std::pair<StateKey, double>> coeffs,
    const CutFingerprint* fingerprint,
    const CutLoadOptions& opts,
    const CutKeyResolver& resolver) -> TransformedCut;

}  // namespace gtopt
