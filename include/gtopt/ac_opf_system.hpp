/**
 * @file      ac_opf_system.hpp
 * @brief     AC-OPF of gtopt's solved dispatch, block by block
 *            (`model_options.ac_opf_mode`, docs/methods/ac-opf.md §4)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * After the LP (and the AC check) of a (scene, phase): one `acopf::solve`
 * per selected (scenario, stage, block) on the plan as solved: lines in
 * service and built, capacitors at their solved size, storage / DC links
 * / demand fixed at the LP values, every generator an OPF unit within its
 * LP column bounds of the block.  Outputs under `<output>/AcOpf/`.
 * Off by default; when off nothing is read or written.
 */

#pragma once

#include <compare>
#include <cstdint>
#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtopt/ac_opf.hpp>
#include <gtopt/error.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class SystemLP;

enum class AcOpfMode : std::uint8_t
{
  off = 0,
  validate = 1,
  redispatch = 2,
  cost = 3,
};

enum class AcOpfWarm : std::uint8_t
{
  none = 0,  ///< DC angles, V = 1, P at the dispatch (cold)
  power_flow = 1,  ///< the NR power flow of the dispatch
  previous_iteration = 2,  ///< the same block's last AC-OPF (by uid)
  scenario = 3,  ///< the first scenario's same block
  neighbor_block = 4,  ///< the previous block of the chunk (by net load)
  automatic = 5,  ///< the first of previous_iteration, scenario,
                  ///< neighbor_block, power_flow that exists
};

/// Which system element an AC-OPF unit comes from: a generator or a
/// switched capacitor bank (a continuous reactive unit).  With the
/// element's own uid it names the unit; uids are only unique within an
/// element class, so the class is part of the key.
enum class AcOpfUnitElement : std::uint8_t
{
  generator = 0,
  capacitor = 1,
};

/// "generator" / "capacitor".
[[nodiscard]] std::string_view to_string(AcOpfUnitElement e) noexcept;

/// The identity of one AC-OPF unit: its element class and uid.
struct AcOpfUnitKey
{
  AcOpfUnitElement element {AcOpfUnitElement::generator};
  int uid {-1};
  [[nodiscard]] auto operator<=>(const AcOpfUnitKey&) const = default;
};

/// The `ac_opf_*` model options, parsed with their defaults.
struct AcOpfConfig
{
  AcOpfMode mode {AcOpfMode::off};
  acopf::Method method {acopf::Method::slp};
  bool all_blocks {false};
  AcOpfWarm warm {AcOpfWarm::automatic};
  std::string nlp_linear_solver {};
  double tolerance {1e-6};
  int max_iterations {300};
  int nlp_max_iterations {3000};
  bool load_shed {false};
  double redispatch_premium {1.0};
  double vmin {0.9};
  double vmax {1.1};
  /// Throws std::invalid_argument on an unknown name / bad value.
  [[nodiscard]] static AcOpfConfig from(const ModelOptions& mo);
};

struct AcOpfStats
{
  int blocks {0};
  int optimal {0};
  int infeasible {0};
  int failed {0};
  int warm {0};
  int fallbacks {0};
  /// Saturating sum of the per-block `int` iteration counts (blocks x
  /// max_iterations, far below 2^31).
  int iterations {0};
  double cost_dc {0.0};  ///< Σ dispatch cost of the solved blocks [$]
  double cost_ac {0.0};  ///< Σ AC-OPF cost [$]
  double redispatch_mwh {0.0};
  double slack_mwh {0.0};  ///< Σ |P slack| · duration
  double seconds {0.0};
};

/// Load-shedding price [USD/MWh] of the AC-OPF bus shed columns:
/// 0 (no shed column) when `ac_opf_load_shed` is off; else
/// `max(PlanningOptionsLP::voll_fallback_price = 1, demand_fail_cost)`,
/// so a case without VOLL (`demand_fail_cost: 0`) still gets its shed
/// columns at 1 USD/MWh instead of losing them (a 0 price drops the
/// column, `acopf::detail::column_sets`).
[[nodiscard]] double ac_opf_shed_cost(bool load_shed,
                                      double demand_fail_cost) noexcept;

/// Run the AC-OPF of a solved system (no-op when `ac_opf_mode` is off).
[[nodiscard]] std::expected<AcOpfStats, Error> ac_opf_refine(
    SystemLP& system, const SolverOptions& solver_options);

/// A per-block warm-start cache keyed by (scenario, stage, block) uid;
/// the stored point is remapped by bus uid / unit key on fetch, so a
/// topology change (new lines, buses or units) keeps what still exists.
/// Thread-safe.  `ac_opf_refine` uses it.
class AcOpfWarmCache
{
public:
  using Key = std::tuple<int, int, int>;  ///< scenario, stage, block uid
  void store(const Key& key,
             const acopf::Result& r,
             std::vector<int> bus_uids,
             std::vector<AcOpfUnitKey> unit_keys,
             std::uint64_t signature);
  /// The start for a problem with these bus uids / unit keys (nullopt:
  /// none).
  [[nodiscard]] std::optional<acopf::WarmStart> fetch(
      const Key& key,
      const std::vector<int>& bus_uids,
      const std::vector<AcOpfUnitKey>& unit_keys,
      std::uint64_t signature) const;
  void clear();
  [[nodiscard]] std::size_t size() const;
  /// The cache of a (scene, phase) for the current run: it survives the
  /// re-solves of one run (SDDP iterations, cascade levels) and is emptied
  /// by `clear_all` at the start of every `PlanningLP::resolve`.
  [[nodiscard]] static AcOpfWarmCache& of(int scene_uid, int phase_uid);
  /// Empty every (scene, phase) cache: a new run starts cold, so its
  /// results never depend on an earlier run in the same process (the key
  /// is only uids, and the remap would feed another case's point as a
  /// start).  References returned by `of` stay valid.
  static void clear_all();

private:
  struct Entry
  {
    acopf::WarmStart w;
    std::vector<int> bus_uids;
    std::vector<AcOpfUnitKey> unit_keys;
  };
  mutable std::mutex m_mutex_;
  std::map<Key, Entry> m_entries_;
};

}  // namespace gtopt
