/**
 * @file      sanity_options.hpp
 * @brief     Thresholds for the data-quality (sanity) warnings of
 *            validate_planning
 * @date      2026-11-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `validate_planning()` runs a set of model-sanity checks that never
 * reject a case: they only warn about data that is legal but almost
 * certainly wrong (rewards above the deficit cost, profiles outside
 * [0, 1], committed units with zero capacity, implausible line
 * impedances, agreement reserve levels without a reservoir floor,
 * volume-driven `bound_rule`s under SDDP / cascade).
 * It also selects the mode of the bound-consistency check
 * (`bound_check`), which CAN reject a case.
 * This struct holds the tunable thresholds.  Every field is optional;
 * the `effective_*()` accessors supply the defaults.
 *
 * JSON: `{"options": {"sanity_options": {"line_xr_max": 200}}}`.
 */

#pragma once

#include <gtopt/basic_types.hpp>
#include <gtopt/bound_check_enums.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/pampl_limits.hpp>
#include <gtopt/seepage_check_enums.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

struct SanityOptions
{
  /// Master switch.  Unset = enabled.
  OptBool enable {};

  /// A water-right reward (`FlowRight.uvalue > 0`, `fcost < 0`, the
  /// global `hydro_use_value`) above `ratio × demand fail cost` is
  /// flagged as a phantom reward: the LP would rather shed load than
  /// forgo the reward.  Default 1.0.
  OptReal reward_fail_cost_ratio {};

  /// Slack on the per-unit profile range check: values outside
  /// `[-tol, 1 + tol]` are flagged.  Default 1e-6.
  OptReal profile_tolerance {};

  /// A line whose `|X|/V²` differs from the median of its kV class by
  /// more than this factor (either direction) is flagged as an
  /// impedance outlier.  Default 50.
  OptReal line_x_outlier_factor {};

  /// Minimum number of lines in a kV class before the outlier test runs
  /// (a median of two lines says nothing).  Default 5.
  OptInt line_x_min_class_size {};

  /// Reactance in per-unit on a 100 MVA base (`100·|X|/V²`, lines with
  /// a known kV only) above this value is flagged as implausible.
  /// Default 5.0 p.u.
  OptReal line_x_pu_max {};

  /// `|X| / R` above this value is flagged (lines with `R > 0`).
  /// Applies to same-kV branches; transformers use `transformer_xr_max`.
  /// Default 100.
  OptReal line_xr_max {};

  /// `|X| / R` ceiling of transformer branches (both bus voltages known
  /// and different by more than 5 %).  A transformer's `R` carries only
  /// its copper loss, so large units routinely exceed the line ceiling
  /// (500/220 kV autotransformers at X/R 100-130); a value far above
  /// this still points at an `R` in the wrong unit.  Default 300.
  OptReal transformer_xr_max {};

  /// Number of top offenders named in each summary line.  Default 5.
  OptInt max_offenders {};

  /// Reservoir seepage-line check: `off`, `warn` (default)
  /// or `strict`.  Independent of `enable`: it can raise input errors (a
  /// line that leaves no feasible volume), which `enable = false` must
  /// not hide.  See `reservoir_seepage_check.hpp`.
  std::optional<SeepageCheckMode> seepage_check {};

  /// Slack of the seepage-line check: volume comparisons [hm³] and the
  /// continuity of the piecewise line at its break-points [m³/s].
  /// Default 1e-3.
  OptReal seepage_tolerance {};

  /// Load-time bound-consistency check: `off`, `warn` or
  /// `strict` (default).  Scans the effective per-(stage, block) bounds,
  /// inline and file-backed alike (pmin <= pmax, lmin <= lmax,
  /// emin <= emax, commitment floor vs pmax, initial_power, ...).  Under
  /// `strict` an inversion is an input error raised before any LP is
  /// built.  Independent of `enable`.  See `bound_check_enums.hpp`.
  std::optional<BoundCheckMode> bound_check {};

  /// Offenders listed one per line by the bound check before the rest
  /// is summarised as a count.  Default 20.
  OptInt bound_check_max_lines {};

  /// Warn (one summary line) when `method` is `sddp` or `cascade` and a
  /// FlowRight / VolumeRight `bound_rule` is driven by a reservoir volume:
  /// `update_lp` sets those bounds from the stage-start volume, which the
  /// Benders cuts never see, so LB > UB can appear.  Default true; set
  /// false for cases that rely on such rules on purpose (Laja / Maule).
  /// Also silenced by `enable = false`.
  OptBool state_bound_rule_check {};

  /// Worker threads of the validation passes (`validate_planning`, the
  /// bound check): 0 (default) = the work pool's physical-core target,
  /// 1 = serial (the historical path), N = at most N.  The findings and
  /// their order are identical for every value; cases below a size
  /// threshold stay serial.  Independent of `enable`.
  OptInt validation_threads {};

  /// End-of-run hydro check: relative difference [p.u.] between the
  /// generation of the turbines with a volume-dependent production
  /// factor and `eff·pf(V)·q` at the final volumes above which the run
  /// log carries a warning (below it, an info line).  Default 0.01.  Off
  /// with `enable = false`.  See `hydro_factor_gap.hpp`.
  OptReal hydro_factor_tolerance {};

  /// Input limits and validation switches of the PAMPL and user
  /// constraint parsers (untrusted input).  Independent of `enable`:
  /// the limits default ON.  See `pampl_limits.hpp`.
  PamplLimits pampl_limits {};

  constexpr void merge(const SanityOptions& other) noexcept
  {
    merge_opt(enable, other.enable);
    merge_opt(reward_fail_cost_ratio, other.reward_fail_cost_ratio);
    merge_opt(profile_tolerance, other.profile_tolerance);
    merge_opt(line_x_outlier_factor, other.line_x_outlier_factor);
    merge_opt(line_x_min_class_size, other.line_x_min_class_size);
    merge_opt(line_x_pu_max, other.line_x_pu_max);
    merge_opt(line_xr_max, other.line_xr_max);
    merge_opt(transformer_xr_max, other.transformer_xr_max);
    merge_opt(max_offenders, other.max_offenders);
    merge_opt(seepage_check, other.seepage_check);
    merge_opt(seepage_tolerance, other.seepage_tolerance);
    merge_opt(bound_check, other.bound_check);
    merge_opt(bound_check_max_lines, other.bound_check_max_lines);
    merge_opt(state_bound_rule_check, other.state_bound_rule_check);
    merge_opt(validation_threads, other.validation_threads);
    merge_opt(hydro_factor_tolerance, other.hydro_factor_tolerance);
    pampl_limits.merge(other.pampl_limits);
  }

  static constexpr DefaultRef<Real> default_reward_fail_cost_ratio {
      "sanity",
      "reward-fail-cost-ratio",
  };
  static constexpr DefaultRef<Real> default_profile_tolerance {
      "sanity",
      "profile-tolerance",
  };
  static constexpr DefaultRef<Real> default_line_x_outlier_factor {
      "sanity",
      "line-x-outlier-factor",
  };
  static constexpr DefaultRef<Int> default_line_x_min_class_size {
      "sanity",
      "line-x-min-class-size",
  };
  static constexpr DefaultRef<Real> default_line_x_pu_max {
      "sanity",
      "line-x-pu-max",
  };
  static constexpr DefaultRef<Real> default_line_xr_max {
      "sanity",
      "line-xr-max",
  };
  static constexpr DefaultRef<Real> default_transformer_xr_max {
      "sanity",
      "transformer-xr-max",
  };
  static constexpr DefaultRef<Int> default_max_offenders {
      "sanity",
      "max-offenders",
  };
  static constexpr DefaultRef<Real> default_hydro_factor_tolerance {
      "sanity",
      "hydro-factor-tolerance",
  };

  [[nodiscard]] constexpr bool effective_enable() const noexcept
  {
    return enable.value_or(DefaultRef<bool> {"sanity", "enable"});
  }
  [[nodiscard]] constexpr Real effective_reward_fail_cost_ratio() const noexcept
  {
    return reward_fail_cost_ratio.value_or(default_reward_fail_cost_ratio);
  }
  [[nodiscard]] constexpr Real effective_profile_tolerance() const noexcept
  {
    return profile_tolerance.value_or(default_profile_tolerance);
  }
  [[nodiscard]] constexpr Real effective_line_x_outlier_factor() const noexcept
  {
    return line_x_outlier_factor.value_or(default_line_x_outlier_factor);
  }
  [[nodiscard]] constexpr Int effective_line_x_min_class_size() const noexcept
  {
    return line_x_min_class_size.value_or(default_line_x_min_class_size);
  }
  [[nodiscard]] constexpr Real effective_line_x_pu_max() const noexcept
  {
    return line_x_pu_max.value_or(default_line_x_pu_max);
  }
  [[nodiscard]] constexpr Real effective_line_xr_max() const noexcept
  {
    return line_xr_max.value_or(default_line_xr_max);
  }
  [[nodiscard]] constexpr Real effective_transformer_xr_max() const noexcept
  {
    return transformer_xr_max.value_or(default_transformer_xr_max);
  }
  [[nodiscard]] constexpr Int effective_max_offenders() const noexcept
  {
    return max_offenders.value_or(default_max_offenders);
  }
  [[nodiscard]] constexpr Real effective_hydro_factor_tolerance() const noexcept
  {
    return hydro_factor_tolerance.value_or(default_hydro_factor_tolerance);
  }
  [[nodiscard]] constexpr bool effective_state_bound_rule_check() const noexcept
  {
    return state_bound_rule_check.value_or(
        DefaultRef<bool> {"sanity", "state-bound-rule-check"});
  }
  static constexpr DefaultRef<Int> default_validation_threads {
      "sanity",
      "validation-threads",
  };
  [[nodiscard]] constexpr int effective_validation_threads() const noexcept
  {
    return static_cast<int>(
        validation_threads.value_or(default_validation_threads));
  }
  [[nodiscard]] constexpr SeepageCheckMode effective_seepage_check()
      const noexcept
  {
    return seepage_check.value_or(
        DefaultRef<SeepageCheckMode> {"sanity", "seepage-check"});
  }
  [[nodiscard]] constexpr Real effective_seepage_tolerance() const noexcept
  {
    return seepage_tolerance.value_or(
        DefaultRef<Real> {"sanity", "seepage-tolerance"});
  }
  /// Default of ``bound_check``: ``[sanity] bound-check`` (``strict``).
  static constexpr DefaultRef<BoundCheckMode> default_bound_check_mode {
      "sanity",
      "bound-check",
  };
  /// Default of ``bound_check_max_lines``: ``[sanity]
  /// bound-check-max-lines`` (20).
  static constexpr DefaultRef<Int> default_bound_check_max_lines {
      "sanity",
      "bound-check-max-lines",
  };

  [[nodiscard]] BoundCheckMode effective_bound_check() const noexcept
  {
    return bound_check.value_or(default_bound_check_mode.value());
  }
  [[nodiscard]] Int effective_bound_check_max_lines() const noexcept
  {
    return bound_check_max_lines.value_or(
        default_bound_check_max_lines.value());
  }
};

}  // namespace gtopt
