/**
 * @file      variable_scale.hpp
 * @brief     VariableScale struct and VariableScaleMap for LP variable scaling
 * @date      Mon Mar 17 04:00:00 2026
 * @author    Marcelo Matus
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides a JSON-configurable mechanism for defining LP variable scale
 * factors per element class, variable name, and optional element UID.
 *
 * The `VariableScale` struct defines a single scale entry:
 * ```json
 * {"class_name": "Reservoir", "variable": "energy", "scale": 1000.0}
 * ```
 *
 * An array of these entries lives in `PlanningOptions::variable_scales` and is
 * resolved at runtime by `VariableScaleMap::lookup()` with the following
 * priority:
 *
 *   1. Per-element override (matching class + variable + UID)
 *   2. Per-class default   (matching class + variable, no UID)
 *   3. Fallback default    (1.0 = no scaling)
 *
 * All LP variable scaling is configured exclusively via `variable_scales`;
 * there are no per-element `energy_scale` fields.
 *
 * Global options (`scale_theta`, `scale_alpha`) are auto-injected into the
 * `variable_scales` array by `PlanningOptionsLP`.  All scales follow the
 * same convention `physical = LP × scale`:
 *   - `Bus.theta`:  scale = 1 / scale_theta (the `scale_theta` option
 *     enlarges: θ_LP = scale_theta · θ; scale_theta = 1e4 → scale = 1e-4,
 *     theta ~0.01 rad → LP ~100)
 *   - `Sddp.alpha`: scale_alpha = 1e7   (alpha ~1e8 $ → LP ~10)
 *   - `Reservoir.energy`: energy_scale = 1000 (energy ~1e6 → LP ~1000)
 *
 * Users can override per-element (UID-specific) entries in `variable_scales`
 * for fine-grained control.
 */

#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <functional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include <gtopt/basic_types.hpp>
#include <gtopt/hash_map.hpp>

namespace gtopt
{

/**
 * @brief Scale definition for an LP variable.
 *
 * Convention: `physical_value = LP_value × scale`.
 *
 * When `uid` is set, the scale applies only to the element with that UID.
 * When `uid` is absent, the scale applies to all elements of the given class.
 */
struct VariableScale
{
  /// Element class (e.g. `"Bus"`, `"Reservoir"`).  Owning `std::string`:
  /// JSON deserialisation binds these zero-copy into the *transient* parse
  /// buffer that `parse_planning_json` frees on return, so a
  /// `std::string_view` here dangled — a heap-use-after-free later read by
  /// `auto_scale_reservoirs` (found by ThreadSanitizer).  Owning the string
  /// is correct and cheap; the programmatic call sites just build a small
  /// string from a constexpr `full_name()`.  `VariableScaleMap` still holds
  /// `string_view` keys into these strings — the source must outlive the map
  /// (contract unchanged).
  std::string class_name {};
  std::string variable {};  ///< Variable name (e.g. "theta", "energy")
  Uid uid {unknown_uid};  ///< Element UID (unknown_uid = all elements)
  Real scale {1.0};  ///< physical = LP × scale
  std::string name {};  ///< Element name (informational)
};

// Structural guard for the heap-use-after-free fixed here (found by TSan in
// `auto_scale_reservoirs`).  These fields are deserialised zero-copy from the
// TRANSIENT JSON parse buffer (`json_string_raw`), which `parse_planning_json`
// frees on return — so they MUST own their storage.  If someone regresses one
// to `std::string_view`, the programmatic sites (`.class_name {constant}`)
// would still compile — binding a view into static constexpr data, safe THERE
// — but every JSON-deserialised entry would silently dangle again,
// reintroducing the bug.  This turns that regression into a compile error.
static_assert(std::is_same_v<decltype(VariableScale::class_name), std::string>,
              "VariableScale::class_name must be an owning std::string, not a "
              "std::string_view: it is JSON-deserialised from the transient "
              "parse buffer (see the field comment).");
static_assert(std::is_same_v<decltype(VariableScale::variable), std::string>,
              "VariableScale::variable must be an owning std::string — see "
              "class_name.");
static_assert(std::is_same_v<decltype(VariableScale::name), std::string>,
              "VariableScale::name must be an owning std::string — see "
              "class_name.");

/**
 * @brief Lookup table for variable scales built from an array of
 * VariableScale.
 *
 * Resolution order for `lookup(class_name, variable, uid)`:
 *   1. Entry matching (class_name, variable, uid)   — per-element
 *   2. Entry matching (class_name, variable, -1)    — per-class
 *   3. Fallback: 1.0
 *
 * Optimized for millions of lookups with very few insertions.
 * Open-addressing `gtopt::hash_map`s keyed by string_views (no temporary
 * string allocations): `lookup` runs once per LP column (`add_col`) and
 * each `LinearProblem` owns a copy, so a node-based map paid a pointer
 * chase per probe and a node allocation per entry per copy.  The maps
 * are only probed, never iterated.
 */
class VariableScaleMap
{
public:
  VariableScaleMap() = default;

  explicit VariableScaleMap(std::span<const VariableScale> scales)
  {
    // Partition into per-element and per-class entries using ranges
    auto element_entries = scales
        | std::views::filter([](const auto& vs)
                             { return vs.uid != unknown_uid; });
    auto class_entries = scales
        | std::views::filter([](const auto& vs)
                             { return vs.uid == unknown_uid; });

    // ElementKey / ClassKey hold `std::string_view` keys backed by the
    // source `VariableScale` objects (which in turn reference either
    // static-lifetime constexpr constants or the JSON parser's stable
    // string pool).  Caller must keep the source alive for the map's
    // lifetime — same contract as `std::string_view` keys in
    // `linear_problem.cpp:679`.
    for (const auto& vs : element_entries) {
      m_element_classes_.emplace(ClassKey {
          .class_name = vs.class_name,
          .variable = vs.variable,
      });
      m_element_scales_.emplace(
          ElementKey {
              .class_name = vs.class_name,
              .variable = vs.variable,
              .uid = vs.uid,
          },
          vs.scale);
    }
    for (const auto& vs : class_entries) {
      m_class_scales_.emplace(
          ClassKey {
              .class_name = vs.class_name,
              .variable = vs.variable,
          },
          vs.scale);
    }
  }

  /// Look up the scale for a (class, variable, uid) triple.
  /// Returns the most specific match, or 1.0 if none found.
  /// No temporary string allocations — uses transparent hash lookup.
  [[nodiscard]] double lookup(std::string_view class_name,
                              std::string_view variable,
                              Uid uid = unknown_uid) const noexcept
  {
    // 1. Per-element match
    if (uid != unknown_uid) {
      const ElementKey kv {
          .class_name = class_name,
          .variable = variable,
          .uid = uid,
      };
      if (const auto it = m_element_scales_.find(kv);
          it != m_element_scales_.end())
      {
        return it->second;
      }
    }

    // 2. Per-class match
    const ClassKey kv {
        .class_name = class_name,
        .variable = variable,
    };
    if (const auto it = m_class_scales_.find(kv); it != m_class_scales_.end()) {
      return it->second;
    }

    // 3. Default
    return 1.0;
  }

  [[nodiscard]] bool empty() const noexcept
  {
    return m_element_scales_.empty() && m_class_scales_.empty();
  }

  /// The uid-independent part of `lookup` for one (class, variable)
  /// pair: the per-class scale (1.0 when none) and whether any
  /// per-element entry exists for the pair.  When `has_element_entries`
  /// is false, `lookup(class_name, variable, uid)` equals `class_scale`
  /// for EVERY uid, so a caller may memoise it (see
  /// `VariableScaleCache`).
  struct ClassResolution
  {
    double class_scale {1.0};
    bool has_element_entries {false};
  };

  [[nodiscard]] ClassResolution resolve_class(
      std::string_view class_name, std::string_view variable) const noexcept
  {
    const ClassKey kv {
        .class_name = class_name,
        .variable = variable,
    };
    const auto it = m_class_scales_.find(kv);
    return {
        .class_scale = (it != m_class_scales_.end()) ? it->second : 1.0,
        .has_element_entries =
            !m_element_classes_.empty() && m_element_classes_.contains(kv),
    };
  }

private:
  // ── Hash helper: combine hashes ─────────────────────────────────────
  static constexpr size_t hash_combine(size_t h1, size_t h2) noexcept
  {
    // boost::hash_combine formula
    return h1 ^ (h2 + size_t {0x9e3779b9} + (h1 << 6U) + (h1 >> 2U));
  }

  // ── Per-element key: (class_name, variable, uid) ────────────────────

  /// Map key (non-owning).  Backed by the source `VariableScale`'s
  /// `string_view` fields — caller must keep the source alive for the
  /// map's lifetime.
  struct ElementKey
  {
    std::string_view class_name;
    std::string_view variable;
    Uid uid;

    bool operator==(const ElementKey&) const = default;
  };

  struct ElementHash
  {
    [[nodiscard]] size_t operator()(const ElementKey& k) const noexcept
    {
      auto h = std::hash<std::string_view> {}(k.class_name);
      h = hash_combine(h, std::hash<std::string_view> {}(k.variable));
      h = hash_combine(h, std::hash<Uid> {}(k.uid));
      return h;
    }
  };

  struct ElementEqual
  {
    [[nodiscard]] bool operator()(const ElementKey& a,
                                  const ElementKey& b) const noexcept
    {
      return a == b;
    }
  };

  // ── Per-class key: (class_name, variable) ───────────────────────────

  /// Map key (non-owning).  Same lifetime contract as `ElementKey`.
  struct ClassKey
  {
    std::string_view class_name;
    std::string_view variable;

    bool operator==(const ClassKey&) const = default;
  };

  struct ClassHash
  {
    [[nodiscard]] size_t operator()(const ClassKey& k) const noexcept
    {
      auto h = std::hash<std::string_view> {}(k.class_name);
      h = hash_combine(h, std::hash<std::string_view> {}(k.variable));
      return h;
    }
  };

  struct ClassEqual
  {
    [[nodiscard]] bool operator()(const ClassKey& a,
                                  const ClassKey& b) const noexcept
    {
      return a == b;
    }
  };

  hash_map<ElementKey, double, ElementHash, ElementEqual> m_element_scales_;
  hash_map<ClassKey, double, ClassHash, ClassEqual> m_class_scales_;
  /// (class, variable) pairs that have at least one per-element entry.
  hash_set<ClassKey, ClassHash, ClassEqual> m_element_classes_;
};

/**
 * @brief Memo of `VariableScaleMap::lookup` for one LP build.
 *
 * `LinearProblem::add_col` resolves the scale of every labelled column
 * through the map: two string hashes and up to two probes per column,
 * although a build adds millions of columns from a handful of
 * (class, variable) pairs.  This cache keeps the uid-independent part
 * (`VariableScaleMap::resolve_class`) of the last pairs seen in a small
 * direct-mapped table keyed on the IDENTITY of the two string_views
 * (data pointer + size, no hashing of the contents), like
 * `detail::StringHashMemo` of the deferred label check.  That relies on
 * the contract `LinearProblem` already has for `SparseCol::class_name` /
 * `variable_name`: the viewed text stays alive and unchanged for the
 * life of the problem (the labels are read again at `flatten`).  Equal
 * text behind a different pointer only misses.  When the pair has
 * per-element entries and the uid is known, the full
 * `VariableScaleMap::lookup` runs, so the result is always exactly
 * `vsm.lookup(class_name, variable, uid)`.
 *
 * Not thread-safe (one cache per `LinearProblem`, which one thread
 * builds); the map is passed per call, so `clear()` must be called when
 * the map changes.
 */
class VariableScaleCache
{
public:
  static constexpr std::size_t kSlots = 16;

  [[nodiscard]] double lookup(const VariableScaleMap& vsm,
                              std::string_view class_name,
                              std::string_view variable,
                              Uid uid) noexcept
  {
    auto& slot = m_slots_[slot_of(class_name, variable)];
    if (!slot.valid || slot.class_data != class_name.data()
        || slot.class_size != class_name.size()
        || slot.var_data != variable.data() || slot.var_size != variable.size())
    {
      slot = Slot {
          .class_data = class_name.data(),
          .class_size = class_name.size(),
          .var_data = variable.data(),
          .var_size = variable.size(),
          .res = vsm.resolve_class(class_name, variable),
          .valid = true,
      };
    }
    if (slot.res.has_element_entries && uid != unknown_uid) {
      return vsm.lookup(class_name, variable, uid);
    }
    return slot.res.class_scale;
  }

  void clear() noexcept { m_slots_ = {}; }

private:
  struct Slot
  {
    const char* class_data {nullptr};
    std::size_t class_size {0};
    const char* var_data {nullptr};
    std::size_t var_size {0};
    VariableScaleMap::ClassResolution res {};
    bool valid {false};
  };

  [[nodiscard]] static std::size_t slot_of(std::string_view class_name,
                                           std::string_view variable) noexcept
  {
    const auto a = std::bit_cast<std::uintptr_t>(class_name.data());
    const auto b = std::bit_cast<std::uintptr_t>(variable.data());
    const auto h = (a >> 3U) ^ ((b >> 3U) * 0x9e3779b97f4a7c15ULL);
    return static_cast<std::size_t>((h ^ (h >> 17U)) & (kSlots - 1));
  }

  std::array<Slot, kSlots> m_slots_ {};
};

}  // namespace gtopt
