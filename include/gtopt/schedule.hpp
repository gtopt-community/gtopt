/**
 * @file      schedule.hpp
 * @brief     Typed schedule wrapper for indexed field data
 * @date      Sun Jun  1 15:35:26 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the Schedule template class, which wraps a FieldSched
 * and resolves its values into Arrow-indexed arrays for LP construction.
 */

#pragma once

#include <gtopt/field_sched.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/input_traits.hpp>

namespace gtopt
{

template<typename Type, typename... Uid>
class Schedule : public InputTraits
{
public:
  using value_type = Type;
  using vector_type = InputTraits::idx_vector_t<Type, Uid...>;
  using FSched = FieldSched<Type, vector_type>;

  using array_vector_uid_idx_v = InputTraits::array_vector_uid_idx_v<Uid...>;

private:
  FSched m_sched_;
  array_vector_uid_idx_v m_arrow_array_uid_;
  /// Arrow values of a file-backed schedule, resolved once (see
  /// `InputTraits::resolve_sched_values`); empty otherwise or when
  /// `input_options.schedule_value_cache` is false.
  sched_values_t<Type> m_values_ {};

public:
  Schedule() = default;

  explicit Schedule(FSched psched)
      : m_sched_(std::move(psched))
  {
  }

  template<typename InputContext>
  explicit Schedule(const InputContext& ic,
                    std::string_view cname,
                    const Id& id,
                    FSched psched)
      : m_sched_(std::move(psched))
      , m_arrow_array_uid_(ic.template get_array_index<Type, FSched, Uid...>(
            m_sched_, cname, id))
      , m_values_(schedule_value_cache_enabled(ic.system_context())
                      ? resolve_sched_values<Type>(m_arrow_array_uid_)
                      : sched_values_t<Type> {})
  {
    SPDLOG_DEBUG("Schedule: cname '{}' id '{} {}'", cname, id.first, id.second);
  }

  [[nodiscard]] constexpr Type at(Uid... uids) const
  {
    return at_sched_cached<Type>(
        m_sched_, m_arrow_array_uid_, &m_values_, uids...);
  }

  /// Optional block-level lookup: returns std::nullopt when the key is
  /// absent from the schedule index.  Mirrors OptSchedule::optval so
  /// callers can skip missing entries without catching out_of_range.
  [[nodiscard]] constexpr std::optional<Type> optval(Uid... uids) const
  {
    return optval_sched_cached<Type>(
        m_sched_, m_arrow_array_uid_, &m_values_, uids...);
  }
};

template<typename Type, typename... Uid>
class OptSchedule : public InputTraits
{
public:
  using value_type = Type;
  using vector_type = InputTraits::idx_vector_t<Type, Uid...>;
  using FSched = FieldSched<Type, vector_type>;
  using OptFSched = std::optional<FSched>;

  using array_vector_uid_idx_v = InputTraits::array_vector_uid_idx_v<Uid...>;

private:
  OptFSched m_sched_;
  array_vector_uid_idx_v m_arrow_array_uids_;
  /// Arrow values of a file-backed schedule, resolved once (see
  /// `InputTraits::resolve_sched_values`); empty otherwise or when
  /// `input_options.schedule_value_cache` is false.
  sched_values_t<Type> m_values_ {};

public:
  OptSchedule() = default;

  explicit OptSchedule(OptFSched sched)
      : m_sched_(std::move(sched))
  {
  }

  explicit OptSchedule(const InputContext& ic,
                       std::string_view cname,
                       const Id& id,
                       OptFSched psched)
      : m_sched_(std::move(psched))
  {
    SPDLOG_DEBUG(
        "OptSchedule: cname '{}' id '{} {}'", cname, id.first, id.second);
    if (m_sched_) {
      m_arrow_array_uids_ = ic.template get_array_index<Type, FSched, Uid...>(
          m_sched_.value(), cname, id);
      if (schedule_value_cache_enabled(ic.system_context())) {
        m_values_ = resolve_sched_values<Type>(m_arrow_array_uids_);
      }
    }
  }

  [[nodiscard]] constexpr bool has_value() const
  {
    return m_sched_.has_value();
  }

  constexpr explicit operator bool() const { return has_value(); }

  [[nodiscard]] constexpr std::optional<Type> at(Uid... uids) const
  {
    if (m_sched_) {
      return at_sched_cached<Type>(
          *m_sched_, m_arrow_array_uids_, &m_values_, uids...);
    }
    return {};
  }

  [[nodiscard]] constexpr std::optional<Type> optval(Uid... uids) const
  {
    if (m_sched_) {
      return optval_sched_cached<Type>(
          *m_sched_, m_arrow_array_uids_, &m_values_, uids...);
    }
    return {};
  }
};

using ActiveSched = Schedule<IntBool, StageUid>;
using OptActiveSched = OptSchedule<IntBool, StageUid>;

// Per-(stage, block) IntBool schedule — the block-resolved analog of
// `ActiveSched`.  Backs `Line.in_service` (line open/closed per block).
using TBIntBoolSched = Schedule<IntBool, StageUid, BlockUid>;
using OptTBIntBoolSched = OptSchedule<IntBool, StageUid, BlockUid>;

// Per-(scenario, stage, block) IntBool schedule.  Backs
// `Line.scenario_in_service` (line open/closed per scenario and block).
using STBIntBoolSched = Schedule<IntBool, ScenarioUid, StageUid, BlockUid>;
using OptSTBIntBoolSched =
    OptSchedule<IntBool, ScenarioUid, StageUid, BlockUid>;

using TRealSched = Schedule<Real, StageUid>;
using STRealSched = Schedule<Real, ScenarioUid, StageUid>;
using TBRealSched = Schedule<Real, StageUid, BlockUid>;
using STBRealSched = Schedule<Real, ScenarioUid, StageUid, BlockUid>;

using OptTRealSched = OptSchedule<Real, StageUid>;
using OptSTRealSched = OptSchedule<Real, ScenarioUid, StageUid>;
using OptTBRealSched = OptSchedule<Real, StageUid, BlockUid>;
using OptSTBRealSched = OptSchedule<Real, ScenarioUid, StageUid, BlockUid>;

/// LP-side lookup for an `OptTBSTBRealFieldSched` (a per-(stage, block)
/// schedule that may also vary by scenario, e.g. `Generator.gcost`).
///
/// The TB alternatives (scalar, `[stage][block]` array) are resolved by
/// an `OptTBRealSched` exactly as a plain TB field, so a TB input builds
/// the same LP as before.  The `[scenario][stage][block]` array and the
/// file form go through an `OptSTBRealSched`; a file without a
/// `scenario` column broadcasts over scenarios (the long reader stores
/// the absent axis as a default uid), so a TB file reads the same values.
class OptTBSTBRealSched
{
public:
  using value_type = Real;

private:
  OptTBRealSched m_tb_;
  OptSTBRealSched m_stb_;

  [[nodiscard]] static auto tb_part(OptTBSTBRealFieldSched& sched)
      -> OptTBRealFieldSched
  {
    if (!sched.has_value()) {
      return std::nullopt;
    }
    if (const auto* v = std::get_if<Real>(&*sched)) {
      return TBRealFieldSched {*v};
    }
    if (auto* v = std::get_if<std::vector<std::vector<Real>>>(&*sched)) {
      return TBRealFieldSched {std::move(*v)};
    }
    return std::nullopt;
  }

  [[nodiscard]] static auto stb_part(OptTBSTBRealFieldSched& sched)
      -> OptSTBRealFieldSched
  {
    if (!sched.has_value()) {
      return std::nullopt;
    }
    if (auto* v = std::get_if<FileSched>(&*sched)) {
      return STBRealFieldSched {std::move(*v)};
    }
    if (auto* v =
            std::get_if<std::vector<std::vector<std::vector<Real>>>>(&*sched))
    {
      return STBRealFieldSched {std::move(*v)};
    }
    return std::nullopt;
  }

public:
  OptTBSTBRealSched() = default;

  // Templated on the context so the member schedules (and the array-index
  // machinery that needs a complete SystemContext) are only instantiated
  // at the point of use, as for `Schedule`.
  template<typename IC>
  explicit OptTBSTBRealSched(const IC& ic,
                             std::string_view cname,
                             const Id& id,
                             OptTBSTBRealFieldSched psched)
      : m_tb_(ic, cname, id, tb_part(psched))
      , m_stb_(ic, cname, id, stb_part(psched))
  {
  }

  [[nodiscard]] constexpr bool has_value() const
  {
    return m_tb_.has_value() || m_stb_.has_value();
  }

  constexpr explicit operator bool() const { return has_value(); }

  /// True when the value is read through the scenario axis (3-D array or
  /// file); false for the scenario-independent scalar / 2-D array.
  [[nodiscard]] constexpr bool scenario_indexed() const
  {
    return m_stb_.has_value();
  }

  [[nodiscard]] constexpr std::optional<Real> at(ScenarioUid sc,
                                                 StageUid st,
                                                 BlockUid b) const
  {
    return m_stb_.has_value() ? m_stb_.at(sc, st, b) : m_tb_.at(st, b);
  }

  [[nodiscard]] constexpr std::optional<Real> optval(ScenarioUid sc,
                                                     StageUid st,
                                                     BlockUid b) const
  {
    return m_stb_.has_value() ? m_stb_.optval(sc, st, b) : m_tb_.optval(st, b);
  }
};

// Per-(stage, block) Uid schedule — Uid is a strong-type alias for
// `int32_t`, so the OptSchedule infra reuses the int32 access path
// (Schedule<int32_t, StageUid, BlockUid>).  Consumed by GeneratorLP to
// resolve the per-block fuel-uid override.  See Generator.fuel_per_block.
using TBUidSchedRT = Schedule<Uid, StageUid, BlockUid>;
using OptTBUidSchedRT = OptSchedule<Uid, StageUid, BlockUid>;

}  // namespace gtopt
