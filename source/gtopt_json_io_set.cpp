/**
 * @file      gtopt_json_io_set.cpp
 * @brief     --set key=value overlay for Planning (split from
 * gtopt_json_io.cpp)
 * @date      2026-04-09
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Contains apply_set_options() and its helpers.  Instantiates
 * from_json<Planning> for JSON overlay merging.
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <expected>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/constraint_parser.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_strict.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/json_canonicalize.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

// ── --set key=value support ───────────────────────────────────────────

/// True when @p v is one RFC 8259 number token
/// (`-?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?`).  The range is not
/// checked here: the strict JSON check of the overlay reports an
/// out-of-range literal (`1e-400`) as such.
[[nodiscard]] constexpr bool is_json_number(std::string_view v) noexcept
{
  std::size_t i = 0;
  const auto digit = [&v](std::size_t k) noexcept
  { return k < v.size() && v[k] >= '0' && v[k] <= '9'; };
  const auto digits = [&](std::size_t k) noexcept
  {
    while (digit(k)) {
      ++k;
    }
    return k;
  };
  if (i < v.size() && v[i] == '-') {
    ++i;
  }
  if (!digit(i)) {
    return false;
  }
  i = v[i] == '0' ? i + 1 : digits(i);
  if (i < v.size() && v[i] == '.') {
    if (!digit(i + 1)) {
      return false;
    }
    i = digits(i + 1);
  }
  if (i < v.size() && (v[i] == 'e' || v[i] == 'E')) {
    ++i;
    if (i < v.size() && (v[i] == '+' || v[i] == '-')) {
      ++i;
    }
    if (!digit(i)) {
      return false;
    }
    i = digits(i);
  }
  return i == v.size();
}

/// A `--set` value as JSON text: `true` / `false` / `null` and a JSON
/// number token as written, anything else as a JSON string (escaped by
/// daw_json_link: quotes, backslashes, control characters).
[[nodiscard]] std::string to_json_value(const std::string& v)
{
  if (v == "true" || v == "false" || v == "null" || is_json_number(v)) {
    return v;
  }
  return to_json_text(v, "--set");
}

/// A path component consisting entirely of ASCII digits is interpreted
/// as an array index during overlay synthesis.  Used by
/// `build_set_option_json` to distinguish object keys from positional
/// array indices in dotted `--set` paths.
[[nodiscard]] constexpr bool is_array_index(std::string_view s) noexcept
{
  return !s.empty()
      && std::ranges::all_of(
          s, [](char c) noexcept { return c >= '0' && c <= '9'; });
}

/// Largest array index a `--set` path may name.  The overlay holds one
/// empty-object placeholder per index below it, so `level_array.
/// 1000000000.x` would allocate gigabytes before the merge refused it.
constexpr std::size_t k_max_set_array_index = 4096;

/// The array index @p s (`is_array_index` holds).  Throws
/// `std::invalid_argument` above `k_max_set_array_index`; a value that
/// overflowed `std::size_t` used to read as 0, i.e. the first element.
[[nodiscard]] std::size_t parse_array_index(std::string_view s)
{
  std::size_t idx = 0;
  const auto* const first = std::to_address(s.begin());
  const auto* const last = std::to_address(s.end());
  const auto [ptr, ec] = std::from_chars(first, last, idx);
  if (ec != std::errc {} || ptr != last || idx > k_max_set_array_index) {
    throw std::invalid_argument(
        std::format("array index {} in a --set path is out of range [0, {}]",
                    s,
                    k_max_set_array_index));
  }
  return idx;
}

/// Legacy short keys that used to live directly on `PlanningOptions`
/// but were moved under `model_options` in §11 of
/// `docs/analysis/naming-conventions.md`.  Apply this rewrite before
/// path-splitting so existing CLI invocations like
/// `--set demand_fail_cost=5000` continue to resolve.  Also applies
/// the two §11.10 renames (reserve_fail_cost → reserve_shortage_cost,
/// hydro_fail_cost → hydro_spill_cost).
[[nodiscard]] std::string rewrite_legacy_model_options_key(
    std::string_view dotted_key)
{
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 13>
      legacy = {
          {
              {"demand_fail_cost", "model_options.demand_fail_cost"},
              {"reserve_fail_cost", "model_options.reserve_shortage_cost"},
              {"reserve_shortage_cost", "model_options.reserve_shortage_cost"},
              {"hydro_fail_cost", "model_options.hydro_spill_cost"},
              {"hydro_spill_cost", "model_options.hydro_spill_cost"},
              {"hydro_use_value", "model_options.hydro_use_value"},
              {"use_line_losses", "model_options.use_line_losses"},
              {"loss_segments", "model_options.loss_segments"},
              {"use_kirchhoff", "model_options.use_kirchhoff"},
              {"use_single_bus", "model_options.use_single_bus"},
              {"kirchhoff_threshold", "model_options.kirchhoff_threshold"},
              {"scale_objective", "model_options.scale_objective"},
              {"scale_theta", "model_options.scale_theta"},
          },
      };
  // Only rewrite if the *first* segment is one of the legacy short keys
  // (i.e., the user wrote `--set demand_fail_cost=…`, not
  // `--set model_options.demand_fail_cost=…`).
  const auto first_dot = dotted_key.find('.');
  const auto head = dotted_key.substr(0, first_dot);
  for (const auto& [alias, canonical] : legacy) {
    if (head == alias) {
      if (first_dot == std::string_view::npos) {
        return std::string {canonical};
      }
      std::string out {canonical};
      out += dotted_key.substr(first_dot);  // includes leading '.'
      return out;
    }
  }
  return std::string {dotted_key};
}

/// daw_json_link shapes of the overlay: an object of already-serialised
/// member values (one member per level) and an array of them.  The keys
/// are escaped by daw; the values are JSON text written by daw
/// (`to_json_value`) or by these shapes.
using SetRawMember = daw::json::json_raw_no_name<std::string>;
using SetRawObject =
    daw::json::json_key_value_no_name<std::map<std::string, std::string>,
                                      SetRawMember>;
using SetRawArray =
    daw::json::json_array_no_name<SetRawMember, std::vector<std::string>>;

/// `{"<key>": <value_json>}`.
[[nodiscard]] std::string set_overlay_object(std::string_view key,
                                             std::string value_json)
{
  std::map<std::string, std::string> members;
  members.emplace(std::string {key}, std::move(value_json));
  return to_json_text<SetRawObject>(members, "--set");
}

/// The object holding `parts[first..]` (see `build_set_option_json`).
// NOLINTNEXTLINE(misc-no-recursion): one level per path component
[[nodiscard]] std::string set_overlay_from(
    std::span<const std::string_view> parts,
    std::size_t first,
    std::string_view json_val)
{
  // Index components are consumed by the key before them (the array it
  // opens); a leading or trailing one yields an empty object.
  while (first < parts.size() && is_array_index(parts[first])) {
    ++first;
  }
  if (first == parts.size()) {
    return to_json_text<SetRawObject>(std::map<std::string, std::string> {},
                                      "--set");
  }
  const auto key = parts[first];
  if (first + 1 == parts.size()) {
    return set_overlay_object(key, std::string {json_val});
  }
  auto inner = set_overlay_from(parts, first + 1, json_val);
  if (!is_array_index(parts[first + 1])) {
    return set_overlay_object(key, std::move(inner));
  }
  // `idx` empty-object placeholders before the target element: merging
  // an empty overlay element against the base is a no-op.
  std::vector<std::string> elements(
      parse_array_index(parts[first + 1]),
      to_json_text<SetRawObject>(std::map<std::string, std::string> {},
                                 "--set"));
  elements.push_back(std::move(inner));
  return set_overlay_object(key, to_json_text<SetRawArray>(elements, "--set"));
}

/// Build a minimal Planning JSON overlay from a dotted key and the JSON
/// text of a value (`to_json_value`).  The key is a dotted path relative to
/// `planning.options`, e.g.
/// `"sddp_options.forward_solver_options.threads"`.  The result is a
/// valid JSON string like:
/// `{"options":{"sddp_options":{"forward_solver_options":{"threads":8}}}}`
///
/// Path components consisting entirely of digits are treated as array
/// indices.  `cascade_options.level_array.0.sddp_options.max_iterations`
/// produces
/// `{"options":{"cascade_options":{"level_array":[{"sddp_options":{"max_iterations":…}}]}}}`.
/// Indices > 0 emit leading empty-object placeholders so the target
/// lands at the requested position; the merge side leaves untouched
/// elements alone (see `CascadeOptions::merge`).
///
/// Written through daw_json_link: every key is escaped, so a quote or a
/// control character in a key names one (unknown) member instead of
/// adding others.
[[nodiscard]] std::string build_set_option_json(std::string_view dotted_key_in,
                                                std::string_view json_val)
{
  const auto rewritten = rewrite_legacy_model_options_key(dotted_key_in);
  const std::string_view dotted_key {rewritten};

  // `std::ranges::to<std::vector>()` has a libstdc++-14 / clang-21
  // compatibility issue (forward_like before definition): explicit loop.
  std::vector<std::string_view> parts;
  for (auto r : dotted_key | std::views::split('.')) {
    parts.emplace_back(r.data(), r.size());
  }
  return set_overlay_object("options", set_overlay_from(parts, 0, json_val));
}

/// A whole-string number for a `--set solver_options.<field>=value`
/// setter.  `std::stoi` / `std::stod` stop at the first character they
/// cannot use, so `threads=1.5` set 1, `threads=4e3` set 4 and
/// `time_limit=60s` set 60 without an error; `std::from_chars` over the
/// whole value refuses them and reports a value outside the range of
/// @p T.  A leading `+` is accepted, as `std::stoi` did.
template<typename T>
[[nodiscard]] T require_number(std::string_view option_name,
                               std::string_view value)
{
  auto text = value;
  if (text.size() > 1 && text.front() == '+' && text[1] != '-') {
    text.remove_prefix(1);
  }
  T parsed {};
  const auto* const first = std::to_address(text.begin());
  const auto* const last = std::to_address(text.end());
  const auto [ptr, ec] = std::from_chars(first, last, parsed);
  if (text.empty() || ec != std::errc {} || ptr != last) {
    if constexpr (std::is_integral_v<T>) {
      throw std::invalid_argument(std::format(
          "invalid value '{}' for option '{}' (expected an integer in [{}, "
          "{}])",
          value,
          option_name,
          std::numeric_limits<T>::min(),
          std::numeric_limits<T>::max()));
    }
    throw std::invalid_argument(
        std::format("invalid value '{}' for option '{}' (expected a number)",
                    value,
                    option_name));
  }
  return parsed;
}

/// Signature of a single SolverOptions field setter: takes the struct, the
/// field name (so `require_bool`/`require_enum` can build a good error
/// message without re-typing the literal) and the raw string value.  A
/// captureless lambda converts to this function pointer.
using SolverFieldSetter = void (*)(SolverOptions&,
                                   std::string_view,
                                   const std::string&);

/// Registry of `--set solver_options.<field>=value` setters, keyed by JSON
/// field name — the single source of truth for the settable SolverOptions
/// surface.  Adding a field is one entry here (the "every settable field
/// round-trips" test guards the set).  Replaced an ~18-branch
/// `if (field == ...)` chain where forgetting a branch silently dropped the
/// field — the defect behind the `crossover` regression.
[[nodiscard]] const std::unordered_map<std::string_view, SolverFieldSetter>&
solver_field_setters()
{
  static const std::unordered_map<std::string_view, SolverFieldSetter>
      registry {
          {"threads",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.threads = require_number<int>(n, v); }},
          {"log_level",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.log_level = require_number<int>(n, v); }},
          {"max_fallbacks",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.max_fallbacks = require_number<int>(n, v); }},
          {"presolve",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.presolve = require_bool(n, v); }},
          {"advanced_basis",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.advanced_basis = require_bool(n, v); }},
          {"crossover",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.crossover = require_enum<CrossoverMode>(n, v); }},
          {"force_barrier_crossover",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.force_barrier_crossover = require_bool(n, v); }},
          {"memory_emphasis",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.memory_emphasis = require_bool(n, v); }},
          {"mip_polish",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_polish = require_bool(n, v); }},
          {"barrier_solver",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.barrier_solver = require_enum<BarrierSolver>(n, v); }},
          {"hipo_engine",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.hipo_engine = require_enum<HipoEngine>(n, v); }},
          {"dual_pricing",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.dual_pricing = require_enum<DualPricing>(n, v); }},
          {"mip_lp_algorithm",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_lp_algorithm = require_enum<LPAlgo>(n, v); }},
          {"mip_polish_algorithm",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_polish_algorithm = require_enum<LPAlgo>(n, v); }},
          {"mip_polish_crossover",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_polish_crossover = require_enum<CrossoverMode>(n, v); }},
          {"mip_heuristic_effort",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_heuristic_effort = require_number<double>(n, v); }},
          {"mip_root_diving",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_root_diving = require_enum<MipRootDiving>(n, v); }},
          {"basis_lu",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.basis_lu = require_enum<BasisLu>(n, v); }},
          {"kappa_mode",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.kappa_mode = require_enum<KappaMode>(n, v); }},
          {"cold_solve_without_basis",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.cold_solve_without_basis = require_bool(n, v); }},
          {"deterministic_parallel",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.deterministic_parallel = require_bool(n, v); }},
          {"accept_optimal_infeas",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.accept_optimal_infeas = require_bool(n, v); }},
          {"reset_native_params",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.reset_native_params = require_bool(n, v); }},
          {"dse_carry_over",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.dse_carry_over = require_bool(n, v); }},
          {"mip_speed_profile",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_speed_profile = require_bool(n, v); }},
          {"optimal_eps",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.optimal_eps = require_number<double>(n, v); }},
          {"feasible_eps",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.feasible_eps = require_number<double>(n, v); }},
          {"barrier_eps",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.barrier_eps = require_number<double>(n, v); }},
          {"time_limit",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.time_limit = require_number<double>(n, v); }},
          {"mip_gap",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_gap = require_number<double>(n, v); }},
          {"mip_gap_abs",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.mip_gap_abs = require_number<double>(n, v); }},
          {"integrality_tolerance",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.integrality_tolerance = require_number<double>(n, v); }},
          {"param_file",
           [](SolverOptions& o, std::string_view, const std::string& v)
           { o.param_file = v; }},
          {"log_mode",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.log_mode = require_enum<SolverLogMode>(n, v); }},
          {"scaling",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           { o.scaling = require_enum<SolverScaling>(n, v); }},
          // `algorithm` is the one irregular parse: a name (barrier) OR a
          // numeric index (0..4), so its setter is a small inline lambda
          // rather than a uniform `require_*` call.
          {"algorithm",
           [](SolverOptions& o, std::string_view n, const std::string& v)
           {
             if (const auto algo = enum_from_name<LPAlgo>(v)) {
               o.algorithm = *algo;
               return;
             }
             const auto iv = require_number<int>(n, v);
             if (iv < 0
                 || std::cmp_greater_equal(
                     iv, std::to_underlying(LPAlgo::last_algo)))
             {
               throw std::invalid_argument(
                   std::format("algorithm value {} out of range (0–{})",
                               iv,
                               std::to_underlying(LPAlgo::last_algo) - 1));
             }
             o.algorithm = static_cast<LPAlgo>(iv);
           }},
      };
  return registry;
}

/// Set a single field on a SolverOptions struct via the registry.
/// @return true if the field was recognised and set.
// clang-tidy 23 false positive: `so` is mutated through the setter
// function pointer (`it->second(so, ...)`), which the analysis misses.
// NOLINTNEXTLINE(misc-const-correctness)
[[nodiscard]] bool try_set_solver_field(SolverOptions& so,
                                        std::string_view field,
                                        const std::string& value)
{
  const auto& registry = solver_field_setters();
  const auto it = registry.find(field);
  if (it == registry.end()) {
    return false;
  }
  it->second(so, field, value);
  return true;
}

/// Try to handle a --set key=value as a direct SolverOptions field set.
/// Returns true if the key matched a solver_options path and was applied.
[[nodiscard]] bool try_set_solver_options_path(Planning& planning,
                                               std::string_view key,
                                               const std::string& value)
{
  // solver_options.<field>
  constexpr std::string_view pfx_so = "solver_options.";
  if (key.starts_with(pfx_so)) {
    return try_set_solver_field(
        planning.options.solver_options, key.substr(pfx_so.size()), value);
  }

  // sddp_options.forward_solver_options.<field>
  constexpr std::string_view pfx_fwd = "sddp_options.forward_solver_options.";
  if (key.starts_with(pfx_fwd)) {
    auto& fso = planning.options.sddp_options.forward_solver_options;
    if (!fso) {
      fso = SolverOptions {};
    }
    return try_set_solver_field(*fso, key.substr(pfx_fwd.size()), value);
  }

  // sddp_options.backward_solver_options.<field>
  constexpr std::string_view pfx_bwd = "sddp_options.backward_solver_options.";
  if (key.starts_with(pfx_bwd)) {
    auto& bso = planning.options.sddp_options.backward_solver_options;
    if (!bso) {
      bso = SolverOptions {};
    }
    return try_set_solver_field(*bso, key.substr(pfx_bwd.size()), value);
  }

  // monolithic_options.solver_options.<field>
  constexpr std::string_view pfx_mono = "monolithic_options.solver_options.";
  if (key.starts_with(pfx_mono)) {
    auto& mso = planning.options.monolithic_options.solver_options;
    if (!mso) {
      mso = SolverOptions {};
    }
    return try_set_solver_field(*mso, key.substr(pfx_mono.size()), value);
  }

  return false;
}

/// "Invalid --set value" message: @p reason says why the value is wrong.
[[nodiscard]] std::string set_value_error(std::string_view key,
                                          std::string_view value,
                                          std::string_view reason)
{
  return std::format(
      "Invalid --set value '{}' for option '{}': {}", value, key, reason);
}

/// The message of a `--set` overlay that does not parse: an unknown key
/// (with the nearest known keys) or an invalid value.
[[nodiscard]] std::string set_failure_error(std::string_view key,
                                            std::string_view value,
                                            std::string_view overlay_json)
{
  constexpr std::string_view root = "options.";
  const auto strip = [root](std::string_view p)
  { return p.starts_with(root) ? p.substr(root.size()) : p; };
  if (const auto unknown =
          find_unknown_json_member(overlay_json, JsonStrictRoot::planning))
  {
    std::string hint;
    for (const auto& s : unknown->suggestions) {
      hint += hint.empty() ? " (did you mean '" : "', '";
      hint += strip(s);
    }
    if (!hint.empty()) {
      hint += "'?)";
    }
    return std::format("Invalid --set option '{}': unknown option '{}'{}",
                       key,
                       strip(unknown->path),
                       hint);
  }
  if (auto err = validate_json_input(overlay_json, JsonStrictRoot::planning)) {
    return set_value_error(key, value, *err);
  }
  return set_value_error(key, value, "wrongly typed value");
}

/// Give the cascade `level_array` of a one-key @p overlay the size of the
/// configured one, so that `CascadeOptions::merge` merges it level by
/// level.  `build_set_option_json` only creates the levels 0..N of a
/// `cascade_options.level_array.N...` key, and two arrays of different
/// sizes merge by replacement: every configured level would be lost.
///
/// An index past the last configured level is an error (the returned
/// message, with the valid range).  A case without configured levels
/// accepts any index: the key creates the levels 0..N.
[[nodiscard]] std::optional<std::string> fit_level_array_overlay(
    const Planning& planning, Planning& overlay, std::string_view key)
{
  auto& ov_levels = overlay.options.cascade_options.level_array;
  const auto n_levels = planning.options.cascade_options.level_array.size();
  if (ov_levels.empty() || n_levels == 0) {
    return std::nullopt;
  }
  if (ov_levels.size() > n_levels) {
    return std::format(
        "Invalid --set option '{}': cascade level index {} is out of range "
        "[0, {}] (the case configures {} cascade level(s))",
        key,
        ov_levels.size() - 1,
        n_levels - 1,
        n_levels);
  }
  ov_levels.resize(n_levels);
  return std::nullopt;
}

// ── end --set support ─────────────────────────────────────────────────

}  // namespace

std::expected<void, std::string> apply_set_options_checked(
    Planning& planning, const std::vector<std::string>& set_options)
{
  for (const auto& opt : set_options) {
    // daw's writer (to_json_value below) over-reads a string that ends in
    // a truncated UTF-8 sequence: refuse invalid UTF-8 before it.
    if (const auto bad = find_invalid_utf8(opt)) {
      return std::unexpected(std::format(
          "Invalid --set argument: not valid UTF-8 (byte 0x{:02x} at "
          "offset {})",
          static_cast<unsigned>(static_cast<unsigned char>(opt[*bad])),
          *bad));
    }
    const auto eq_pos = opt.find('=');
    if (eq_pos == std::string::npos || eq_pos == 0) {
      return std::unexpected(
          std::format("Invalid --set argument '{}' (expected key=value)", opt));
    }
    auto key = opt.substr(0, eq_pos);
    const auto value = opt.substr(eq_pos + 1);
    // Paths are relative to `planning.options`; the help text and the
    // docs also spell them from the planning root (`--constraint-mode` is
    // `--set planning_options.constraint_mode=...`): drop that root.
    for (const std::string_view root : {"planning_options.", "options."}) {
      if (key.starts_with(root) && key.size() > root.size()) {
        key.erase(0, root.size());
        break;
      }
    }

    // Direct setter for SolverOptions paths (non-optional struct fields)
    try {
      if (try_set_solver_options_path(planning, key, value)) {
        SPDLOG_INFO("--set {}={} applied", key, value);
        continue;
      }
    } catch (const std::exception& ex) {
      return std::unexpected(set_value_error(key, value, ex.what()));
    }

    // JSON overlay approach for all other paths
    const auto json_val = to_json_value(value);
    // Same alias rewrite as the planning files, so legacy / dialect
    // keys (e.g. the deprecated `model_options.battery_annual_loss`)
    // keep working under `--set`.
    std::string json;
    try {
      json = canonicalize_json_keys(build_set_option_json(key, json_val));
    } catch (const std::invalid_argument& ex) {
      return std::unexpected(set_value_error(key, value, ex.what()));
    }

    // A value the strict JSON check rejects (e.g. an out-of-range
    // integer, a number where a string is expected) is handled like a
    // daw parse failure: retried as a string, else reported.
    const auto strict_ok = [](std::string_view text)
    { return !validate_json_input(text, JsonStrictRoot::planning); };

    try {
      if (!strict_ok(json)) {
        throw daw::json::json_exception {
            daw::json::ErrorReason::InvalidNumber,
        };
      }
      auto overlay = daw::json::from_json<Planning>(json_document(json),
                                                    StrictParsePolicy);
      if (auto err = fit_level_array_overlay(planning, overlay, key)) {
        return std::unexpected(std::move(*err));
      }
      planning.merge(std::move(overlay));
      SPDLOG_INFO("--set {}={} applied", key, value);
    } catch (const daw::json::json_exception&) {
      // If auto-typed value failed (e.g. number where string expected),
      // retry with the value as a quoted string
      if (json_val.front() != '"') {
        auto str_json = canonicalize_json_keys(
            build_set_option_json(key, to_json_text(value, "--set")));
        try {
          if (!strict_ok(str_json)) {
            throw daw::json::json_exception {
                daw::json::ErrorReason::InvalidString,
            };
          }
          auto overlay = daw::json::from_json<Planning>(json_document(str_json),
                                                        StrictParsePolicy);
          if (auto err = fit_level_array_overlay(planning, overlay, key)) {
            return std::unexpected(std::move(*err));
          }
          planning.merge(std::move(overlay));
          SPDLOG_INFO("--set {}={} applied (as string)", key, value);
          continue;
        } catch (...) {
        }
      }
      return std::unexpected(set_failure_error(key, value, json));
    } catch (const std::invalid_argument& ex) {
      // An enum-valued member with an unknown name (the enum's
      // constructor throws, listing the valid names).
      return std::unexpected(set_value_error(key, value, ex.what()));
    }
  }
  return {};
}

bool apply_set_options(Planning& planning,
                       const std::vector<std::string>& set_options)
{
  if (auto r = apply_set_options_checked(planning, set_options); !r) {
    SPDLOG_ERROR("{}", r.error());
    return false;
  }
  return true;
}

}  // namespace gtopt
