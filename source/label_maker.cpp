/**
 * @file      label_maker.cpp
 * @brief     Implementation of LabelMaker: the single LP label formatter.
 * @date      2026-04-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>

#include <gtopt/as_label.hpp>
#include <gtopt/ascii_name_cache.hpp>
#include <gtopt/basic_types.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

namespace
{

/// Format a label from (class_name, variable, id) and an unpacked context
/// tuple (e.g. {scenario_uid, stage_uid, block_uid}).  `id` is the element
/// UID (compact style) or its ASCII-fied name (extended style).
template<typename Id, typename Tuple, size_t... Is>
[[nodiscard]] auto label_maker_with_context(
    std::string_view class_name,
    std::string_view variable,
    const Id& id,
    const Tuple& context,
    std::index_sequence<Is...> /*unused*/) -> std::string
{
  return as_label(
      lowercase(class_name), variable, id, std::get<Is>(context)...);
}

/// The id segment under `extended`: the cached ASCII-fied name of
/// (class_name, uid), or empty (keep the UID) when there is no cache or
/// no registered name.
[[nodiscard]] auto label_maker_extended_id(const AsciiNameCache* cache,
                                           std::string_view class_name,
                                           Uid uid) -> std::string_view
{
  if (cache == nullptr) {
    return {};
  }
  // The registry keys classes by snake_case (`LPClassName::snake_case()`);
  // SparseCol / SparseRow carry the PascalCase class name.
  const auto class_snake = snake_case(std::string {class_name});
  return cache->lookup(class_snake, uid);
}

/// Format a label from (class_name, variable, id, LpContext).
template<typename Id>
[[nodiscard]] auto label_maker_format_id(std::string_view class_name,
                                         std::string_view variable,
                                         const Id& id,
                                         const LpContext& context)
    -> std::string
{
  return std::visit(
      [&](const auto& ctx) -> std::string
      {
        using T = std::decay_t<decltype(ctx)>;
        if constexpr (std::same_as<T, std::monostate>) {
          return as_label(lowercase(class_name), variable, id);
        } else {
          return label_maker_with_context(
              class_name,
              variable,
              id,
              ctx,
              std::make_index_sequence<std::tuple_size_v<T>> {});
        }
      },
      context);
}

/// Format a label from (class_name, variable, uid, LpContext).
/// Returns an empty string when `class_name` is empty.  `compact` (and
/// `extended` without a name) renders exactly the pre-#508 label.
[[nodiscard]] auto label_maker_format(LpLabelStyle style,
                                      const AsciiNameCache* cache,
                                      std::string_view class_name,
                                      std::string_view variable,
                                      Uid uid,
                                      const LpContext& context) -> std::string
{
  if (class_name.empty()) {
    return {};
  }
  if (style == LpLabelStyle::extended) {
    if (const auto name = label_maker_extended_id(cache, class_name, uid);
        !name.empty())
    {
      return label_maker_format_id(class_name, variable, name, context);
    }
  }
  return label_maker_format_id(class_name, variable, uid, context);
}

}  // namespace

std::string LabelMaker::make_col_label(const SparseCol& col) const
{
  if (!col_names_enabled()) [[likely]] {
    return {};
  }
  return label_maker_format(m_style_,
                            m_cache_,
                            col.class_name,
                            col.variable_name,
                            col.variable_uid,
                            col.context);
}

std::string LabelMaker::make_row_label(const SparseRow& row) const
{
  if (!row_names_enabled()) [[likely]] {
    return {};
  }
  return label_maker_format(m_style_,
                            m_cache_,
                            row.class_name,
                            row.constraint_name,
                            row.variable_uid,
                            row.context);
}

}  // namespace gtopt
