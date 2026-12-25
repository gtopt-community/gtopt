// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Pins ModelOptions::merge() semantics for the fields added in this
// session — `naming_dialect` and `continuous_phases` — so cascade
// level inheritance (where each level's model_options is merged onto
// the previous level's effective model_options in `cascade_method.
// cpp::solve`) cannot silently drop them.

#include <cstddef>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/model_options.hpp>

using namespace gtopt;

TEST_CASE(
    "ModelOptions::merge — naming_dialect propagates from other")  // NOLINT
{
  // Cascade global model_options sets naming_dialect; the per-level
  // override is empty.  Merge must preserve the global value.
  ModelOptions base;
  base.naming_dialect = OptName {"plp"};

  ModelOptions override_empty;  // no naming_dialect

  base.merge(override_empty);

  REQUIRE(base.naming_dialect.has_value());
  CHECK(base.naming_dialect.value_or("") == "plp");
}

TEST_CASE(
    "ModelOptions::merge — naming_dialect from other wins over base")  // NOLINT
{
  // Cascade global says gtopt, per-level explicitly switches to
  // plexos.  The per-level override wins — same merge_opt semantics
  // as every other optional field.
  ModelOptions base;
  base.naming_dialect = OptName {"gtopt"};

  ModelOptions override_plexos;
  override_plexos.naming_dialect = OptName {"plexos"};

  base.merge(override_plexos);

  REQUIRE(base.naming_dialect.has_value());
  CHECK(base.naming_dialect.value_or("") == "plexos");
}

TEST_CASE(
    "ModelOptions::merge — naming_dialect stays unset when neither sets it")  // NOLINT
{
  ModelOptions a;
  ModelOptions b;

  a.merge(b);

  CHECK_FALSE(a.naming_dialect.has_value());
}

TEST_CASE(
    "ModelOptions::merge — continuous_phases propagates the same way")  // NOLINT
{
  // Parallel test for `continuous_phases`.  The cascade resume path
  // depends on this exact behaviour: --no-mip sets it to "all" on the
  // global ModelOptions, and that must reach every cascade level
  // (none of which override it explicitly under --no-mip).
  ModelOptions base;
  base.continuous_phases = OptName {"all"};

  ModelOptions override_empty;
  base.merge(override_empty);

  REQUIRE(base.continuous_phases.has_value());
  CHECK(base.continuous_phases.value_or("") == "all");
}

TEST_CASE(
    "ModelOptions::has_any — naming_dialect counts toward truthiness")  // NOLINT
{
  // `has_any()` is used by cascade to decide whether a level's
  // model_options block carries any override at all.  Setting
  // naming_dialect alone must register as "yes, has overrides".
  ModelOptions opts;
  CHECK_FALSE(opts.has_any());

  opts.naming_dialect = OptName {"sddp"};
  CHECK(opts.has_any());

  opts.naming_dialect.reset();
  opts.continuous_phases = OptName {"all"};
  CHECK(opts.has_any());
}

TEST_CASE(
    "ModelOptions::covers — naming_dialect contributes to coverage")  // NOLINT
{
  // `covers(other)` returns true iff applying `other` on top of
  // `*this` would not change anything.  Used by cascade level 0 to
  // skip an LP rebuild when the caller-supplied PlanningLP already
  // covers the effective level 0 model options.
  ModelOptions self;
  self.naming_dialect = OptName {"plp"};

  // other does not override naming_dialect → covered.
  ModelOptions other_empty;
  CHECK(self.covers(other_empty));

  // other sets the same value → still covered (no change).
  ModelOptions other_same;
  other_same.naming_dialect = OptName {"plp"};
  CHECK(self.covers(other_same));

  // other sets a different value → NOT covered (would mutate self).
  ModelOptions other_diff;
  other_diff.naming_dialect = OptName {"plexos"};
  CHECK_FALSE(self.covers(other_diff));
}

// ── #1214 H7: every ModelOptions field reaches merge/has_any/covers
// ──
//
// `skip_commitment` was the one field of ~232 missing from all three
// hand-written member lists: a cascade level's `skip_commitment: true`
// was dropped by `merge`, and `covers` let level 0 reuse a caller LP built
// WITH unit commitment.  The sweep walks the JSON contract's
// `to_json_data` tuple (one reference per serialised field, in the same
// order as the member list) so a field added to the struct and its JSON
// contract but forgotten in one of the three methods fails here by name.

namespace model_options_sweep_test
{
namespace
{

template<typename T>
struct is_std_optional : std::false_type
{
};

template<typename T>
struct is_std_optional<std::optional<T>> : std::true_type
{
};

template<std::size_t I, typename L>
struct nth_member;

template<std::size_t I, typename... Ms>
struct nth_member<I, daw::json::json_member_list<Ms...>>
{
  using type = std::tuple_element_t<I, std::tuple<Ms...>>;
};

/// Mutable view of every serialised field of `opts`.  `to_json_data`
/// returns `const&`s; `opts` itself is non-const, so the cast is sound.
template<std::size_t I>
auto& field_of(gtopt::ModelOptions& opts)
{
  using contract = daw::json::json_data_contract<gtopt::ModelOptions>;
  auto&& tup = contract::to_json_data(opts);
  using T = std::remove_cvref_t<
      std::tuple_element_t<I, std::remove_cvref_t<decltype(tup)>>>;
  return const_cast<T&>(std::get<I>(tup));  // NOLINT
}

template<std::size_t I>
void sweep_one(std::vector<std::string>& merge_miss,
               std::vector<std::string>& has_any_miss,
               std::vector<std::string>& covers_miss,
               std::size_t& n_fields)
{
  using contract = daw::json::json_data_contract<gtopt::ModelOptions>;
  using members = typename contract::type;
  const auto nm = nth_member<I, members>::type::name;
  const std::string name(nm.data(), nm.size());

  gtopt::ModelOptions src;
  auto& f = field_of<I>(src);
  using F = std::remove_cvref_t<decltype(f)>;
  static_assert(is_std_optional<F>::value,
                "every ModelOptions field must be optional (unset = inherit)");
  f.emplace();
  ++n_fields;

  gtopt::ModelOptions dst;
  dst.merge(src);
  if (!field_of<I>(dst).has_value()) {
    merge_miss.push_back(name);
  }
  if (!src.has_any()) {
    has_any_miss.push_back(name);
  }
  // An unset base does not cover a set override: applying it changes the
  // base.  (Reused-LP guard of cascade level 0.)
  if (gtopt::ModelOptions {}.covers(src) || !src.covers(src)) {
    covers_miss.push_back(name);
  }
}

template<std::size_t... I>
void sweep_all(std::index_sequence<I...> /*seq*/,
               std::vector<std::string>& merge_miss,
               std::vector<std::string>& has_any_miss,
               std::vector<std::string>& covers_miss,
               std::size_t& n_fields)
{
  (sweep_one<I>(merge_miss, has_any_miss, covers_miss, n_fields), ...);
}

}  // namespace
}  // namespace model_options_sweep_test

TEST_CASE(
    "ModelOptions — merge/has_any/covers sweep every field "
    "(#1214 H7)")  // NOLINT
{
  using namespace model_options_sweep_test;
  using contract = daw::json::json_data_contract<gtopt::ModelOptions>;
  constexpr auto n =
      std::tuple_size_v<std::remove_cvref_t<decltype(contract::to_json_data(
          std::declval<const ModelOptions&>()))>>;
  // A floor, not an exact count: the sweep is generic, the number only
  // guards against the contract being emptied by accident.
  static_assert(n >= 230);

  std::vector<std::string> merge_miss;
  std::vector<std::string> has_any_miss;
  std::vector<std::string> covers_miss;
  std::size_t n_fields = 0;
  sweep_all(std::make_index_sequence<n> {},
            merge_miss,
            has_any_miss,
            covers_miss,
            n_fields);

  CHECK(n_fields == n);
  for (const auto& m : merge_miss) {
    FAIL_CHECK("merge() drops field " << m);
  }
  for (const auto& m : has_any_miss) {
    FAIL_CHECK("has_any() ignores field " << m);
  }
  for (const auto& m : covers_miss) {
    FAIL_CHECK("covers() ignores field " << m);
  }
}

TEST_CASE(
    "Cascade level skip_commitment reaches the level and blocks LP reuse "
    "(#1214 H7)")  // NOLINT
{
  // What `--set cascade_options.level_array.0.model_options.
  // skip_commitment=true` leaves in the level: resolved onto the run's
  // options by the same merge the cascade uses.
  ModelOptions base;  // run options: UC on (skip_commitment unset)
  ModelOptions level;
  level.skip_commitment = OptBool {true};

  for (const auto mode :
       {ModelOptionsInherit::cumulative, ModelOptionsInherit::base})
  {
    const auto eff = resolve_level_model_options(base, base, level, mode);
    REQUIRE(eff.skip_commitment.has_value());
    CHECK(eff.skip_commitment.value_or(false));
  }

  // A caller LP built WITH commitment must not be reused for a level that
  // asks to skip it (cascade_method.cpp, level-0 reuse via covers()).
  auto level_model = base;
  level_model.merge(level);
  CHECK_FALSE(base.covers(level_model));
  CHECK(level_model.covers(level_model));
}
