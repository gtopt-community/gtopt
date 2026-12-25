/**
 * @file      resource_limits.cpp
 * @brief     Opt-in size limits on the input case and the assembled LPs
 * @date      2026-11-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <system_error>

#include <gtopt/compressed_text_file.hpp>
#include <gtopt/resolve_planning_args.hpp>
#include <gtopt/resource_limits.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] std::optional<std::string> over(std::string_view what,
                                              std::size_t n,
                                              const OptInt& limit,
                                              std::string_view option)
{
  if (ResourceLimits::within(limit, n)) {
    return std::nullopt;
  }
  return std::format(
      "Invalid case for the configured limits: {} = {} exceeds the limit {} "
      "(options.resource_limits.{}; unset it or "
      "raise it to accept this case)",
      what,
      n,
      limit.value_or(0),
      option);
}

/// Error when the decompressed content of the existing `.gz` / `.zst`
/// file @p path exceeds @p max_bytes.  A missing or unreadable file is not
/// an error here (the reader reports it).
[[nodiscard]] std::optional<std::string> check_decompressed_size(
    const std::filesystem::path& path, std::optional<std::uint64_t> max_bytes)
{
  std::error_code ec;
  if (!max_bytes.has_value() || !std::filesystem::is_regular_file(path, ec)) {
    return std::nullopt;
  }
#if GTOPT_USE_ARROW
  const auto content = slurp_text_file(path, max_bytes);
  if (content.ok() || !content.status().IsCapacityError()) {
    return std::nullopt;
  }
#else
  // The native reader (issue #1053) reports the cap as a text error with
  // the same wording; only that specific failure is checked for here.
  const auto content = read_text_file(path, max_bytes);
  if (content.has_value()
      || !content.error().contains("exceeds the input size limit"))
  {
    return std::nullopt;
  }
#endif
  return std::format(
      "input file '{}' decompresses to more than the limit of {} bytes "
      "(options.resource_limits.max_input_file_size)",
      path.string(),
      *max_bytes);
}

/// The `resource_limits.max_input_file_size` value given on the command
/// line (`--set key=value`, looked up in @p set_options) as a number, or
/// nullopt when it is not given or does not parse (`apply_set_options`
/// reports the bad value in that case).
[[nodiscard]] std::optional<double> parsed_set_input_file_size(
    const std::vector<std::string>& set_options)
{
  const auto value =
      find_set_option(set_options, "resource_limits.max_input_file_size");
  if (!value.has_value()) {
    return std::nullopt;
  }
  double bytes = 0.0;
  const auto* const first = value->data();
  const auto* const last = first + value->size();
  if (const auto [ptr, ec] = std::from_chars(first, last, bytes);
      ec != std::errc {} || ptr != last)
  {
    return std::nullopt;
  }
  return bytes;
}

}  // namespace

std::optional<std::string> check_simulation_limits(const ResourceLimits& limits,
                                                   std::size_t num_scenarios,
                                                   std::size_t num_stages,
                                                   std::size_t num_blocks)
{
  if (auto e = over(
          "scenarios", num_scenarios, limits.max_scenarios, "max_scenarios"))
  {
    return e;
  }
  if (auto e = over("stages", num_stages, limits.max_stages, "max_stages")) {
    return e;
  }
  return over("blocks", num_blocks, limits.max_blocks, "max_blocks");
}

std::optional<std::string> check_lp_limits(const ResourceLimits& limits,
                                           std::string_view lp_name,
                                           std::size_t rows,
                                           std::size_t cols,
                                           std::size_t nonzeros)
{
  const auto where = [&](std::string_view what)
  { return std::format("LP '{}': {}", lp_name, what); };
  if (auto e = over(where("rows"), rows, limits.max_lp_rows, "max_lp_rows")) {
    return e;
  }
  if (auto e = over(where("columns"), cols, limits.max_lp_cols, "max_lp_cols"))
  {
    return e;
  }
  return over(
      where("non-zeros"), nonzeros, limits.max_lp_nonzeros, "max_lp_nonzeros");
}

std::optional<std::string> check_input_file_size(
    const std::filesystem::path& path, std::optional<std::uint64_t> max_bytes)
{
  if (!max_bytes.has_value()) {
    return std::nullopt;
  }
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size <= *max_bytes) {
    return std::nullopt;
  }
  return std::format(
      "input file '{}' is {} bytes, above the limit of {} bytes "
      "(options.resource_limits.max_input_file_size)",
      path.string(),
      size,
      *max_bytes);
}

std::optional<std::string> check_planning_file_sizes(
    const std::vector<std::string>& planning_files,
    const std::vector<std::string>& set_options)
{
  const auto value = parsed_set_input_file_size(set_options);
  if (!value.has_value()) {
    return std::nullopt;
  }
  const auto max_bytes = ResourceLimits {.max_input_file_size = value}
                             .effective_max_input_file_size();
  if (!max_bytes.has_value()) {
    return std::nullopt;  // explicit <= 0: unlimited
  }
  for (const auto& pf : planning_files) {
    for (const auto& candidate : {pf, pf + ".json"}) {
      // `case.json` stored as `case.json.zst`: the limit applies to the
      // decompressed text (a small compressed file must not bypass it).
      const auto resolved = resolve_json_file(candidate);
      if (auto err = is_compressed_text_file(resolved)
              ? check_decompressed_size(resolved, max_bytes)
              : check_input_file_size(resolved, max_bytes))
      {
        return err;
      }
    }
  }
  return std::nullopt;
}

std::optional<std::uint64_t> planning_input_file_cap(
    const std::vector<std::string>& set_options)
{
  const auto value = parsed_set_input_file_size(set_options);
  if (!value.has_value()) {
    return ResourceLimits::default_max_input_file_size;
  }
  return ResourceLimits {.max_input_file_size = value}.input_file_cap();
}

}  // namespace gtopt
