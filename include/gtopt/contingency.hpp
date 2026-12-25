/**
 * @file      contingency.hpp
 * @brief     Branch contingency (N-1 / N-k outage) element
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `Contingency` names a set of branches that trip together (one line:
 * N-1; several: an N-k group such as a double circuit).  With
 * `model_options.contingency_mode = "preventive"` the dispatch must keep
 * every monitored line within its post-contingency rating after each
 * listed contingency (row C81 of the formulation document, via line
 * outage distribution factors); `"report"` only checks and reports.
 *
 * ### JSON Example
 * ```json
 * {
 *   "contingency_array": [
 *     {"uid": 1, "name": "L4_5", "lines": ["l4_5"]},
 *     {"uid": 2, "name": "DC_5_6", "lines": ["l5_6a", "l5_6b"],
 *      "rating": "lte", "penalty": 5000}
 *   ]
 * }
 * ```
 *
 * @see docs/formulation/mathematical-formulation.md §5.6 quater for the
 *      model and docs/input-data.md §3.37 for the input
 * @see contingency_check.hpp for the screening loop
 */

#pragma once

#include <optional>

#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct Contingency
 * @brief A set of branches and/or generators tripped together (N-1 / N-k)
 *
 * Fields:
 * - `lines`: the branches that trip together (uid or name).  Each must
 *   be an AC branch (a line with a reactance); DC links and
 *   zero-impedance ties are rejected.  May be empty when `generators`
 *   is set (`report` / `corrective`).
 * - `generators`: the generators that trip together (uid or name), in
 *   `report` and `corrective` mode (rejected in `preventive`).
 * - `rating`: the post-contingency rating of the monitored lines for
 *   this contingency, `"normal"`, `"lte"` or `"ste"` (unset:
 *   `model_options.contingency_rating`, default `"ste"`).  Per line the
 *   fallback is ste → lte → normal.
 * - `penalty`: soft-row price [$/MWh] of a post-contingency overload
 *   (unset: `model_options.contingency_penalty`; both unset: hard rows).
 * - `active`: per-stage on/off (a scalar or one entry per stage).
 */
struct Contingency
{
  /// Canonical class name used in LP row labels and outputs.
  static constexpr LPClassName class_name {"Contingency"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional element type/category tag
  OptName description {};  ///< Optional free-text description

  Array<SingleId> lines {};  ///< Branches that trip together
  Array<SingleId>
      generators {};  ///< Generators tripped (`report` / `corrective`)
  OptName rating {};  ///< `normal` / `lte` / `ste` (unset: model option)
  OptReal penalty {};  ///< Soft-row price [$/MWh] (unset: model option)
  /// Lines this contingency monitors (uids or names).  Unset: every line
  /// with `Line.monitored` (default true).  Set: only these lines (the
  /// outage × monitored pairs of an operator's security list, e.g. the
  /// PCP); an empty list monitors nothing.
  std::optional<Array<SingleId>> monitored {};
};

}  // namespace gtopt
