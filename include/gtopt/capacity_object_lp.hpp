/**
 * @file      capacity_object_lp.hpp
 * @brief     Linear programming representation of capacity-constrained objects
 * @date      Thu Mar 27 10:50:18 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * @details This module defines the CapacityObjectLP template class which
 * provides:
 * - Modeling of capacity constraints in linear programming problems
 * - Support for capacity expansion with associated costs
 * - Time-phased capacity tracking across stages
 * - Integration with the GT optimization framework
 *
 * Key features:
 * - Handles both fixed and expandable capacities
 * - Tracks capacity installation and costs separately
 * - Supports derating factors for capacity degradation
 * - Provides output capabilities for solution analysis
 *
 * The class is designed to work with the GT optimization system's:
 * - LinearProblem interface
 * - Input/Output contexts
 * - Stage and scenario indexing
 *
 * @note All capacity values are in the same units as defined by the Object type
 * @see ObjectLP for the base class functionality
 */
#pragma once

#include <gtopt/build_lifetime.hpp>
#include <gtopt/capacity.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object_lp.hpp>

namespace gtopt
{
/**
 * @brief Base class providing capacity constraint logic for LP objects
 *
 * This class handles capacity constraints, expansion capabilities,
 * and associated costs in a linear programming formulation.
 */
struct CapacityObjectBase
{
  static constexpr std::string_view CapainstName {"capainst"};
  static constexpr std::string_view CapacostName {"capacost"};
  static constexpr std::string_view ExpmodName {"expmod"};

  /// LP metadata variable_names for the dependent capainst/capacost
  /// columns that mirror a publisher in the previous phase at a
  /// cross-phase boundary.  Named with a distinct suffix so the
  /// eager duplicate detector in `LinearInterface::add_col` can
  /// tell the dependent mirror apart from the current stage's own
  /// capainst/capacost (which share everything else in the 4-tuple
  /// metadata: class_name, variable_uid, stage context).  The
  /// `StateVariable` lookup key still uses the un-suffixed names
  /// to match the publisher side in the previous phase.
  static constexpr std::string_view CapainstPrevName {"capainst_prev"};
  static constexpr std::string_view CapacostPrevName {"capacost_prev"};

  [[nodiscard]] constexpr const Id& id() const noexcept { return m_id_; }

  template<typename OF>
  constexpr explicit CapacityObjectBase(const InputContext& ic,
                                        const LPClassName cname,
                                        Id pid,
                                        OF&& capacity,
                                        OF&& expcap,
                                        OF&& capmax,
                                        OF&& expmod,
                                        OF&& annual_capcost,
                                        OF&& annual_derating,
                                        OptBool integer_expmod = {})
      : m_class_name_(cname)
      , m_id_(std::move(pid))
      , m_capacity_(ic, cname.full_name(), id(), std::forward<OF>(capacity))
      , m_expcap_(ic, cname.full_name(), id(), std::forward<OF>(expcap))
      , m_capmax_(ic, cname.full_name(), id(), std::forward<OF>(capmax))
      , m_expmod_(ic, cname.full_name(), id(), std::forward<OF>(expmod))
      , m_annual_capcost_(
            ic, cname.full_name(), id(), std::forward<OF>(annual_capcost))
      , m_annual_derating_(
            ic, cname.full_name(), id(), std::forward<OF>(annual_derating))
      , m_integer_expmod_(integer_expmod.value_or(false))
  {
  }

  [[nodiscard]] constexpr auto uid() const noexcept
  {
    return std::get<0>(m_id_);
  }

  /**
   * @brief Set the annuity inputs of an object priced by overnight cost
   *
   * Used where `annual_capcost` is unset at a stage: the LP charges
   * `overnight_capcost × CRF(wacc, economic_life)` per unit-year, `wacc`
   * falling back to the planning-wide `annual_discount_rate`.
   */
  template<typename OF>
  constexpr void set_annuity_inputs(const InputContext& ic,
                                    OF&& overnight_capcost,
                                    OF&& economic_life,
                                    OF&& wacc)
  {
    m_overnight_capcost_ = OptTRealSched {ic,
                                          m_class_name_.full_name(),
                                          id(),
                                          std::forward<OF>(overnight_capcost)};
    m_economic_life_ = OptTRealSched {
        ic, m_class_name_.full_name(), id(), std::forward<OF>(economic_life)};
    m_wacc_ = OptTRealSched {
        ic, m_class_name_.full_name(), id(), std::forward<OF>(wacc)};
  }

  /**
   * @brief Set the fixed O&M cost of the expansion capacity
   *
   * `fixed_om_cost` [$/unit-year] is charged, next to the annuity, on
   * the capacity built from a stage on.  Unset → no fixed O&M.
   */
  template<typename OF>
  constexpr void set_fixed_om_cost(const InputContext& ic, OF&& fixed_om_cost)
  {
    m_fixed_om_cost_ = OptTRealSched {
        ic, m_class_name_.full_name(), id(), std::forward<OF>(fixed_om_cost)};
  }

  /**
   * @brief Set the lifetime [years] of the capacity built
   *
   * A build of the stage starting at τ_s is in service while
   * τ − τ_s < lifetime·8760 h: at the first stage past that age its
   * capacity leaves `capainst` and its annuity leaves `capacost`
   * (OSeMOSYS `OperationalLife` / CAa1; age test and calendar in
   * build_lifetime.hpp).  Unset (default) = builds stay until the end
   * of the horizon — the LP is unchanged.  Only elements that opt in
   * (`HasBuildLifetime`) set it.
   */
  constexpr void set_lifetime(OptReal lifetime) noexcept
  {
    m_lifetime_ = lifetime;
  }

  /// Lifetime [years] of the capacity built (nullopt = no retirement).
  [[nodiscard]] constexpr OptReal lifetime() const noexcept
  {
    return m_lifetime_;
  }

  /**
   * @brief Fixed O&M cost [$/unit-year] at a stage (nullopt when unset)
   */
  [[nodiscard]] OptReal fixed_om_cost_at(StageUid stage_uid) const
  {
    return m_fixed_om_cost_.at(stage_uid);
  }

  /**
   * @brief Annualized investment cost [$/unit-year] at a stage
   *
   * `annual_capcost` when set; else the annuity of `overnight_capcost`
   * at the object's `wacc` (or @p social_rate when unset) over its
   * `economic_life`; else 0.
   */
  [[nodiscard]] double annual_capcost_at(StageUid stage_uid,
                                         double social_rate) const;

  /**
   * @brief Get the column index for capacity at a specific stage
   * @param stage The stage to get column index for
   * @return Optional containing column index if exists
   */
  [[nodiscard]] constexpr auto capacity_col_at(
      const StageLP& stage) const noexcept
  {
    return get_optvalue(capainst_cols, stage.uid());
  }

  /**
   * @brief Get the column index for the expansion-modules variable at a stage
   * @param stage The stage to query
   * @return Optional column index (empty when the object has no expansion
   *         capacity or the stage did not create an expmod column)
   */
  [[nodiscard]] constexpr auto expmod_col_at(
      const StageLP& stage) const noexcept
  {
    return get_optvalue(expmod_cols, stage.uid());
  }

  /**
   * @brief Get the capacity at a specific stage
   * @param stage The stage to query capacity for
   * @param def_capacity Default value if capacity not specified (default:
   * unlimited)
   * @return The capacity at given stage or default if not specified
   */

  /// True when the element is marked for expansion (expcap·expmod > 0
  /// in some stage); known once `add_to_lp` ran for a stage.
  [[nodiscard]] constexpr bool expansion_marked() const noexcept
  {
    return m_expansion_marked_;
  }

  /// True when `capacity` is unset at @p stage.
  [[nodiscard]] constexpr bool capacity_unset(const StageLP& stage) const
  {
    return !m_capacity_.at(stage.uid()).has_value();
  }

  [[nodiscard]] constexpr double capacity_at(
      const StageLP& stage,
      const double def_capacity = std::numeric_limits<double>::max()) const
  {
    return m_capacity_.at(stage.uid()).value_or(def_capacity);
  }

  /// Pair of optional capacity value and optional expansion column index.
  using CapacityAndCol =
      std::pair<std::optional<double>, std::optional<ColIndex>>;

  /**
   * @brief Query capacity value and optional expansion column for a stage.
   *
   * Returns `{std::optional<double>, std::optional<ColIndex>}`.
   * The capacity is `nullopt` when no expansion column exists AND no
   * capacity schedule value is defined — i.e. when the physical capacity
   * is truly undefined.  Callers that need a numeric fallback should use
   * `value_or(default)` on the returned optional.
   *
   * @param stage The stage to query
   * @param lp    Linear problem reference (needed for expansion col bounds)
   */
  [[nodiscard]] constexpr auto capacity_and_col(const StageLP& stage,
                                                LinearProblem& lp) const
      -> CapacityAndCol
  {
    if (auto col = capacity_col_at(stage)) {
      return {lp.get_col_uppb(*col), col};
    }
    // Marked for expansion, capacity unset, no column yet (a stage
    // before the first expansion stage): nothing is installed.
    const auto cap = m_capacity_.at(stage.uid());
    if (!cap && m_expansion_marked_) {
      return {0.0, {}};
    }
    return {cap, {}};
  }

  /**
   * @brief Add capacity constraints to the linear problem
   * @param sc System context providing stage/scenario info
   * @param ampl_class Canonical lowercase PAMPL class name ("generator",
   *                   "demand", "line", "battery", "converter") — used to
   *                   register the stage-level `capainst` column into the
   *                   AMPL variable registry for user-constraint lookups.
   * @param scenario Current scenario
   * @param stage Current stage
   * @param lp Linear problem to modify
   * @return true if successful, false otherwise
   *
   * @details Adds capacity-related variables and constraints:
   * - Capacity installation variables
   * - Capacity cost variables
   * - Expansion model variables (if applicable)
   * - Balance equations between stages
   * - Cost tracking equations
   */
  bool add_to_lp(SystemContext& sc,
                 std::string_view ampl_class,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  /**
   * @brief Add capacity solution data to output context
   * @param out Output context to populate
   * @return true if successful, false otherwise
   *
   * @details Adds:
   * - Solution values for capacity variables
   * - Cost values for capacity variables
   * - Dual values for capacity constraints
   */
  bool add_to_output(OutputContext& out) const;

private:
  template<typename Self, typename ScenarioLP, typename StageLP>
  [[nodiscard]]
  constexpr auto sv_key_p(this const Self& self,
                          const ScenarioLP& scenario,
                          const StageLP& stage,
                          std::string_view col_name) noexcept
  {
    return StateVariable::key(
        scenario, stage, self.m_class_name_, self.uid(), col_name);
  }

  LPClassName m_class_name_ {"CapacityObject"};

  Id m_id_;
  OptTRealSched m_capacity_;
  OptTRealSched m_expcap_;
  OptTRealSched m_capmax_;
  OptTRealSched m_expmod_;
  OptTRealSched m_annual_capcost_;
  OptTRealSched m_annual_derating_;
  bool m_integer_expmod_ {false};
  /// expcap·expmod > 0 in some stage (set by `add_to_lp`): an unset
  /// `capacity` then means "no fixed capacity, only what is built".
  bool m_expansion_marked_ {false};
  /// Annuity inputs (`overnight_capcost` / `economic_life` / `wacc`):
  /// read only where `annual_capcost` is unset.  Empty by default.
  OptTRealSched m_overnight_capcost_ {};
  OptTRealSched m_economic_life_ {};
  OptTRealSched m_wacc_ {};
  /// Fixed O&M [$/unit-year] of the expansion capacity.  Empty by default.
  OptTRealSched m_fixed_om_cost_ {};
  /// Lifetime [years] of the capacity built.  Unset = no retirement.
  OptReal m_lifetime_ {};
  /// Hourly carrying cost [$/unit-h] of each stage's build, kept to
  /// retire the annuity with the build (only filled with a lifetime).
  TIndexHolder<double> m_build_hour_capcost_ {};

  TIndexHolder<ColIndex> capainst_cols;
  TIndexHolder<ColIndex> capacost_cols;
  TIndexHolder<ColIndex> expmod_cols;
  TIndexHolder<RowIndex> capainst_rows;
  TIndexHolder<RowIndex> capacost_rows;
};

/**
 * @brief A linear programming representation of an object with capacity
 * constraints
 *
 * @tparam Object The type of object being modeled, must provide
 * capacity-related attributes
 */
template<typename Object>
struct CapacityObjectLP
    : public ObjectLP<Object>
    , public CapacityObjectBase
{
  using Base = ObjectLP<Object>;
  // `id()` is the stored `CapacityObjectBase::m_id_` (a `const Id&`),
  // not `ObjectLP::id()`, which builds a fresh `pair<Uid, Name>` (a name
  // copy) per call.  The element constructors pass `id()` to some 20-35
  // schedules each (`const Id&` parameters), so the by-value form copied
  // the name that many times per element.  Both carry the same
  // (uid, name): `m_id_` is initialised from `Base::id()` below and no
  // code renames an element after construction.
  using Base::is_active;
  using Base::object;
  using Base::uid;
  using CapacityObjectBase::id;

  using CapacityObjectBase::add_to_lp;
  using CapacityObjectBase::add_to_output;
  using CapacityObjectBase::capacity_and_col;

  /**
   * @brief Construct a new CapacityObjectLP object
   * @tparam ObjectT Type of object being wrapped (deduced)
   * @param pobject The object to wrap, will be moved if rvalue
   * @param ic Input context providing stage/scenario information
   * @param cname Class name for labeling columns/rows
   *
   * @details Initializes all capacity-related schedules from the wrapped
   * object:
   * - Base capacity
   * - Expansion capacity
   * - Maximum capacity
   * - Expansion model
   * - Annual capacity costs
   * - Annual derating factors
   */
  template<typename ObjectT>
  constexpr explicit CapacityObjectLP(ObjectT&& pobject,
                                      const InputContext& ic,
                                      const LPClassName cname)
      : ObjectLP<Object>(std::forward<ObjectT>(pobject), ic, cname)
      , CapacityObjectBase(ic,
                           cname,
                           Base::id(),  // m_id_ is not constructed yet
                           std::move(object().capacity),
                           std::move(object().expcap),
                           std::move(object().capmax),
                           std::move(object().expmod),
                           std::move(object().annual_capcost),
                           std::move(object().annual_derating),
                           object().integer_expmod)
  {
    if constexpr (requires(const Object& o) {
                    o.overnight_capcost;
                    o.economic_life;
                    o.wacc;
                  })
    {
      set_annuity_inputs(ic,
                         std::move(object().overnight_capcost),
                         std::move(object().economic_life),
                         std::move(object().wacc));
    }
    if constexpr (requires(const Object& o) { o.fixed_om_cost; }) {
      set_fixed_om_cost(ic, std::move(object().fixed_om_cost));
    }
    if constexpr (HasBuildLifetime<Object>) {
      set_lifetime(object().lifetime);
    }
  }
};

}  // namespace gtopt
